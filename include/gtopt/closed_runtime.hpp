/**
 * @file      closed_runtime.hpp
 * @brief     Closed by default: plugins only from gtopt's own tree, and a
 *            check of the dynamic-loader environment (#798)
 * @date      2026-12-04
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * gtopt does not pick up code from outside its own tree unless asked to,
 * by hand and on purpose:
 *
 *  - **Own tree.**  An installed gtopt (install marker present) owns its
 *    install prefix; a gtopt inside its build directory owns the build
 *    directory (the build tree is its own "install": developer runs and
 *    ctest); any other copy owns the parent of its directory.
 *  - **Plugins.**  An installed gtopt searches only
 *    `<prefix>/lib/gtopt/plugins`; a build tree keeps its exe-relative
 *    directories.  `$GTOPT_PLUGIN_DIR` (and the old
 *    `/usr/local/lib/gtopt/plugins` fallback) count only when they lie
 *    inside the own tree.  An external directory is ignored with a
 *    warning, unless `--allow-external-plugins` /
 *    `$GTOPT_ALLOW_EXTERNAL_PLUGINS=1` is given, which also warns.
 *  - **Loader environment.**  `LD_PRELOAD`, `LD_AUDIT` and
 *    `LD_LIBRARY_PATH` make the dynamic loader take libraries from
 *    outside the tree.  An installed gtopt warns about them; a build tree
 *    only logs them at debug level (developers and the TSan stage set
 *    `LD_LIBRARY_PATH` on purpose, e.g. for the instrumented snappy);
 *    `--strict-loader` / `$GTOPT_STRICT_LOADER=1` makes them an error
 *    everywhere (exit code 2).
 *
 * The sealed build and `--plugin-trust strict` keep their own, stricter
 * rules (sealed_mode.hpp, plugin_integrity.hpp); these apply on top of
 * nothing, as the default of a normal build.
 */

#pragma once

#include <array>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gtopt
{

/// Opt-in: plugin directories outside gtopt's own tree are searched.
inline constexpr std::string_view k_allow_external_plugins_env =
    "GTOPT_ALLOW_EXTERNAL_PLUGINS";

/// Loader variables (`LD_PRELOAD`, ...) are an error, not a warning.
inline constexpr std::string_view k_strict_loader_env = "GTOPT_STRICT_LOADER";

/// Dynamic-loader variables that load code from outside the tree.
inline constexpr std::array<std::string_view, 3> k_loader_variables {
    "LD_PRELOAD",
    "LD_AUDIT",
    "LD_LIBRARY_PATH",
};

/// What the running executable belongs to.
enum class OwnTreeKind : int
{
  install,  ///< installed (install marker present): the install prefix
  build_tree,  ///< inside the build directory it was built in
  relocated,  ///< anything else: the parent of the executable's directory
};

[[nodiscard]] constexpr std::string_view to_string(OwnTreeKind k) noexcept
{
  switch (k) {
    case OwnTreeKind::install:
      return "install";
    case OwnTreeKind::build_tree:
      return "build tree";
    case OwnTreeKind::relocated:
      return "tree";
  }
  return "tree";
}

/// gtopt's own tree: plugins and libraries inside it are internal.
struct OwnTree
{
  std::filesystem::path root {};
  OwnTreeKind kind {OwnTreeKind::relocated};
};

/// Pure: the own tree of an executable in @p exe_dir.  @p installed is
/// the install-marker detection; @p build_root the build directory the
/// binary was built in ("" = unknown).
[[nodiscard]] OwnTree own_tree_of(const std::filesystem::path& exe_dir,
                                  bool installed,
                                  const std::filesystem::path& build_root);

/// The own tree of the running executable (computed once).
[[nodiscard]] const OwnTree& running_own_tree();

/// Is @p path inside @p root (both made canonical as far as they exist)?
[[nodiscard]] bool path_inside(const std::filesystem::path& path,
                               const std::filesystem::path& root);

/// Parse a boolean environment flag: `1/true/yes/on` → true,
/// `0/false/no/off/""` → false (case-insensitive), anything else →
/// `std::nullopt`.  Shared by every `$GTOPT_*` env flag.
[[nodiscard]] std::optional<bool> parse_env_flag(std::string_view text);

/// An opt-in environment flag value, parsed with parse_env_flag:
///   value                | result
///   ---------------------|-------
///   `1/true/yes/on`      | on (case-insensitive)
///   `0/false/no/off`     | off (case-insensitive)
///   `""` or `nullptr`    | off (set-but-empty or unset)
///   anything else        | off **and a warning** — a garbage value must
///                        | never act as an opt-in (security: silently
///                        | "on" would open what the user tried to close)
/// The warning names @p name when given (the `$GTOPT_*` variable).
[[nodiscard]] bool env_flag_on(const char* value,
                               std::string_view name = {}) noexcept;

/// `$GTOPT_ALLOW_EXTERNAL_PLUGINS` (set by `--allow-external-plugins`).
[[nodiscard]] bool external_plugins_allowed();

/// The plugin directories to search and those refused.
struct PluginDirSelection
{
  std::vector<std::filesystem::path> dirs {};  ///< search these, in order
  std::vector<std::filesystem::path> refused {};  ///< outside, not allowed
  std::vector<std::filesystem::path> external {};  ///< outside, allowed
};

/// Pure: @p env_dir (when not empty) first, then @p defaults; a directory
/// outside @p root is refused unless @p allow_external.
[[nodiscard]] PluginDirSelection select_plugin_dirs(
    std::string_view env_dir,
    const std::vector<std::filesystem::path>& defaults,
    const std::filesystem::path& root,
    bool allow_external);

/// The default plugin directories of a non-sealed, non-strict gtopt in
/// @p exe_dir: `<prefix>/lib/gtopt/plugins` only for an install, the
/// exe-relative build-tree directories (and the legacy
/// `/usr/local/lib/gtopt/plugins`, kept only when inside the own tree or
/// allowed) otherwise.
[[nodiscard]] std::vector<std::filesystem::path> default_plugin_dirs(
    const std::filesystem::path& exe_dir, OwnTreeKind kind);

/// The running process's plugin search path (closed by default): reads
/// `$GTOPT_PLUGIN_DIR` and the opt-in, logs one warning per refused or
/// allowed external directory.  Used by the solver, NLP and sparse-LU
/// registries.
[[nodiscard]] std::vector<std::filesystem::path> closed_plugin_search_dirs(
    const std::filesystem::path& exe_dir);

/// Pure: the loader variables set (non-empty) in an environment read
/// through @p get, as "NAME=value" strings.
[[nodiscard]] std::vector<std::string> loader_variables_set(
    const std::function<const char*(const char*)>& get);

/// The verdict on the loader environment.
struct LoaderEnvVerdict
{
  enum class Level : int
  {
    none,  ///< nothing set
    debug,  ///< set, build tree: debug log only
    warn,  ///< set, installed: a warning
    error,  ///< set, strict: the run stops (exit 2)
  };
  Level level {Level::none};
  std::string message {};
};

/// Pure: the verdict for @p vars in a tree of @p kind under @p strict.
[[nodiscard]] LoaderEnvVerdict loader_env_verdict(
    const std::vector<std::string>& vars, OwnTreeKind kind, bool strict);

/// Pure: is the strict loader implied without `--strict-loader`?  Yes for
/// an INSTALLED sealed gtopt (#1214): its plugins and their
/// run-time companions are loaded from verified descriptors, and
/// `LD_LIBRARY_PATH` / `LD_PRELOAD` / `LD_AUDIT` would let the dynamic
/// loader take an unverified library instead (HiPO's
/// `dlopen("libhighs_extras.so")`).  A build-tree sealed binary keeps the
/// warning (developer and sanitizer runs set them on purpose).
[[nodiscard]] bool strict_loader_implied(OwnTreeKind kind,
                                         bool sealed) noexcept;

/// The verdict on the running process's loader environment
/// (`$GTOPT_STRICT_LOADER`, the own tree of the running executable).  The
/// caller reports it: `gtopt_cli` prints a warning or error on stderr
/// (never stdout: `gtopt --version | head -1` must stay the version).
[[nodiscard]] LoaderEnvVerdict running_loader_env_verdict();

}  // namespace gtopt
