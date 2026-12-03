/**
 * @file      sealed_mode.hpp
 * @brief     Sealed build: external code is loaded only after it is
 *            verified against the signed install manifest
 * @date      2026-12-02
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A sealed gtopt (CMake `-DGTOPT_SEALED=ON`; a link-time switch, the
 * objects are the default build's) loads a solver, NLP or sparse-LU
 * plugin only when the file, its directories and its SHA-256 match the
 * signed install manifest, and loads it from the verified descriptor
 * (`sealed_loader.hpp`).  Manifest-listed dependencies of a plugin (the
 * vendor solver library a site installs) are verified the same way.
 * `$GTOPT_PLUGIN_DIR` is ignored unless it lies inside the install.
 * Optionally (`GTOPT_STATIC_BUILD`, a site variant) open-source backends
 * are linked into the executable as well.
 *
 * Design and threat model: docs/security/sealed-install.md.
 */

#pragma once

#include <filesystem>
#include <span>
#include <string>
#include <string_view>

#include <gtopt/solver_backend.hpp>

namespace gtopt::sealed
{

/// True when this executable was linked as a sealed gtopt: the sealed
/// link defines the weak symbol `gtopt_sealed_marker`
/// (`-Wl,--defsym=gtopt_sealed_marker=main`, cmake_local/SealedBuild.cmake),
/// so the same compiled objects give a normal or a sealed binary.
[[nodiscard]] bool built_sealed() noexcept;

/// Marker carried by every sealed-mode refusal (load errors, logs).
inline constexpr std::string_view refusal_marker = "[sealed build]";

/// Sealed mode is in force: always in a sealed binary, and in a normal
/// one only while a test forced it (`set_active_for_testing`).
[[nodiscard]] bool active() noexcept;

/// Unit tests only: force sealed mode on / off in a normal build.  It has
/// no effect in a sealed binary, where sealed mode cannot be turned off.
void set_active_for_testing(bool on) noexcept;

/// Error text for a refused load of external module @p path of kind
/// @p what (`solver plugin`, `NLP plugin`, ...) because of @p why.
[[nodiscard]] std::string load_refusal(std::string_view what,
                                       const std::filesystem::path& path,
                                       std::string_view why);

}  // namespace gtopt::sealed

namespace gtopt
{

/// Entry points of a solver backend linked into the executable (the same
/// functions a `libgtopt_solver_*.so` exports, with a per-backend symbol
/// prefix so several backends coexist in one binary).  Required:
/// `abi_version`, `name`, `solver_names`, `create`.  Optional (may be
/// null): `infinity`, `resource_descriptor`.
struct BuiltinSolverPlugin
{
  solver_plugin_abi_version_fn abi_version {nullptr};
  solver_plugin_name_fn name {nullptr};
  solver_plugin_names_fn solver_names {nullptr};
  solver_backend_factory_fn create {nullptr};
  solver_plugin_infinity_fn infinity {nullptr};
  solver_plugin_resource_desc_fn resource_descriptor {nullptr};
};

/// Why @p plugin cannot be registered (a required entry point is null,
/// the ABI differs from `k_solver_abi_version`, it names no solver), or
/// an empty string when it is valid.
[[nodiscard]] std::string builtin_plugin_problem(
    const BuiltinSolverPlugin& plugin);

/// Install the table of built-in backends.  Called once, from a static
/// initialiser of the generated `gtopt_builtin_solvers.cpp` (static
/// sealed build, `GTOPT_SEALED_SOLVERS`), before
/// `SolverRegistry::instance()` is first used; the registry registers
/// every entry when it is constructed.
void set_builtin_solver_plugins(
    std::span<const BuiltinSolverPlugin> plugins) noexcept;

/// The table installed by `set_builtin_solver_plugins` (empty by default).
[[nodiscard]] std::span<const BuiltinSolverPlugin>
builtin_solver_plugins() noexcept;

}  // namespace gtopt
