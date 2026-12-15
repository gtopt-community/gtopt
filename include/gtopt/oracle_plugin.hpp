/**
 * @file      oracle_plugin.hpp
 * @brief     Loading a stability oracle plugin (`libgtopt_oracle_<name>.so`)
 *            through the one PluginLoader
 * @date      2026-12-08
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The table is `oracle_plugin.h` (C, ABI `GTOPT_ORACLE_ABI`).  The plugin
 * is searched like every other plugin kind: closed by default
 * (closed_runtime.hpp: gtopt's own tree only; `$GTOPT_PLUGIN_DIR` outside
 * it needs `--allow-external-plugins` / `$GTOPT_ALLOW_EXTERNAL_PLUGINS=1`),
 * sealed installs from their verified plugin directory only, with the
 * pre-load (location, build-id) and post-load (build tag, entry point,
 * ABI) checks of `PluginLoader`.
 */

#pragma once

#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/oracle_plugin.h>
#include <gtopt/plugin_loader.hpp>

namespace gtopt
{

/// The oracle plugin kind (plugin_loader.hpp).
struct StabilityOracleKind
{
  static constexpr std::string_view label = "stability oracle plugin";
  static constexpr std::string_view prefix = "libgtopt_oracle_";
  using Entry = gtopt_oracle_entry;
  static constexpr const char* entry_symbol = "gtopt_oracle_stability_v1";

  [[nodiscard]] static bool accepts(const gtopt_oracle_ops& t) noexcept
  {
    // abi: the table must be of THIS ABI.  struct_size: the plugin's
    // sizeof(gtopt_oracle_ops) — at least every op of this table, so no
    // op pointer the host calls lies beyond what the plugin really
    // initialised (audit 2026-12, P1: a v1 table reads its old `abi` as
    // struct_size here and fails this check).  When a future ABI appends
    // ops, the host gates each new op on
    // `t.struct_size >= offsetof(gtopt_oracle_ops, <field>) + sizeof(...)`
    // before its first call.
    return t.abi == GTOPT_ORACLE_ABI
        && t.struct_size >= sizeof(gtopt_oracle_ops);
  }
};

using OracleLoader = PluginLoader<StabilityOracleKind>;

/// A loaded oracle table and where it came from.
struct OraclePlugin
{
  const gtopt_oracle_ops* ops {nullptr};
  std::filesystem::path path {};
};

/// Why no oracle plugin was loaded: every refusal seen, one per line, and
/// the directories searched.
struct OracleLoadError
{
  std::string message {};
  std::vector<PluginRefusal> refusals {};
  std::vector<std::filesystem::path> searched {};
};

/// The plugin directories an oracle is searched in (the process's closed
/// search path; the sealed install's verified directory when sealed).
[[nodiscard]] std::vector<std::filesystem::path> oracle_plugin_dirs();

/// `libgtopt_oracle_<name>.so` from the first of @p dirs that has an
/// acceptable one.
[[nodiscard]] std::expected<OraclePlugin, OracleLoadError> load_oracle_plugin(
    std::string_view name, std::span<const std::filesystem::path> dirs);

/// `load_oracle_plugin(name, oracle_plugin_dirs())`.
[[nodiscard]] std::expected<OraclePlugin, OracleLoadError> load_oracle_plugin(
    std::string_view name = "stability");

}  // namespace gtopt
