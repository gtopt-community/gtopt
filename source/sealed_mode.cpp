/**
 * @file      sealed_mode.cpp
 * @brief     Sealed build: mode switch, refusals, built-in solver table
 * @date      2026-12-02
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <atomic>
#include <bit>
#include <cstdint>
#include <format>

#include <gtopt/sealed_mode.hpp>

#ifndef _WIN32
// Defined only by a sealed link (`--defsym=gtopt_sealed_marker=main`):
// its address is then non-null.  Never called.  Not on Windows: sealed
// builds are Linux-only (cmake_local/SealedBuild.cmake), and GNU ld for
// PE/COFF does not resolve a weak undefined reference to null (the
// .refptr auto-import stub needs a definition: link error).
extern "C" [[gnu::weak]] void gtopt_sealed_marker();
#endif

namespace gtopt::sealed
{

namespace
{
std::atomic<bool>& testing_override() noexcept
{
  static std::atomic<bool> value {false};
  return value;
}
}  // namespace

bool built_sealed() noexcept
{
#ifdef _WIN32
  return false;  // sealed builds are Linux-only
#else
  // A weak undefined symbol resolves to null in a normal link.  (Through
  // bit_cast: a plain `&f != nullptr` may be folded or warned about.)
  return std::bit_cast<std::uintptr_t>(&gtopt_sealed_marker) != 0;
#endif
}

bool active() noexcept
{
  return built_sealed() || testing_override().load(std::memory_order_relaxed);
}

void set_active_for_testing(bool on) noexcept
{
  testing_override().store(on, std::memory_order_relaxed);
}

std::string load_refusal(std::string_view what,
                         const std::filesystem::path& path,
                         std::string_view why)
{
  return std::format(
      "Refusing to load {} {} {}: {} (a sealed gtopt loads only files listed "
      "in its signed install manifest; docs/security/sealed-install.md)",
      what,
      path.string(),
      refusal_marker,
      why);
}

}  // namespace gtopt::sealed

namespace gtopt
{

namespace
{
struct BuiltinTable
{
  std::atomic<const BuiltinSolverPlugin*> data {nullptr};
  std::atomic<std::size_t> size {0};
};

BuiltinTable& builtin_table() noexcept
{
  static BuiltinTable table;
  return table;
}
}  // namespace

std::string builtin_plugin_problem(const BuiltinSolverPlugin& plugin)
{
  if (plugin.abi_version == nullptr || plugin.name == nullptr
      || plugin.solver_names == nullptr || plugin.create == nullptr)
  {
    return "built-in solver backend is missing a required entry point";
  }
  const auto* name = plugin.name();
  const std::string_view label = name != nullptr ? name : "?";
  if (name == nullptr || label.empty()) {
    return "built-in solver backend has no name";
  }
  if (const int abi = plugin.abi_version(); abi != k_solver_abi_version) {
    return std::format(
        "built-in solver backend '{}' ABI version {} != expected {}",
        label,
        abi,
        k_solver_abi_version);
  }
  const auto* const* names = plugin.solver_names();
  if (names == nullptr || *names == nullptr) {
    return std::format("built-in solver backend '{}' provides no solver",
                       label);
  }
  return {};
}

void set_builtin_solver_plugins(
    std::span<const BuiltinSolverPlugin> plugins) noexcept
{
  auto& table = builtin_table();
  table.size.store(plugins.size(), std::memory_order_relaxed);
  table.data.store(plugins.data(), std::memory_order_release);
}

std::span<const BuiltinSolverPlugin> builtin_solver_plugins() noexcept
{
  const auto& table = builtin_table();
  const auto* data = table.data.load(std::memory_order_acquire);
  if (data == nullptr) {
    return {};
  }
  return {data, table.size.load(std::memory_order_relaxed)};
}

}  // namespace gtopt
