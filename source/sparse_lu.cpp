/**
 * @file      sparse_lu.cpp
 * @brief     gtopt's sparse LU plugins (KLU / SuperLU) for gtopt-lu
 * @date      Sun Nov 29 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The numerical core is gtopt-lu (gtlu).  This file is what stays in
 * gtopt: the plugin search path (closed by default / sealed), the
 * pre-load integrity checks, the dlopen of `libgtopt_sparse_lu_<name>`
 * and the probe that hands the plugin tables to gtopt-lu.
 */

#include <cstdlib>
#include <expected>
#include <filesystem>
#include <format>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/closed_runtime.hpp>
#include <gtopt/platform/dynlib.hpp>
#include <gtopt/platform/platform.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/plugin_integrity.hpp>
#include <gtopt/plugin_loader.hpp>
#include <gtopt/sealed_loader.hpp>
#include <gtopt/sealed_mode.hpp>
#include <gtopt/sparse_lu.hpp>
#include <gtopt/sparse_lu_backend.hpp>

namespace gtopt::sparse_lu
{

namespace plugin_detail
{

std::filesystem::path exe_dir(const std::filesystem::path& self)
{
  if (self.empty()) {
    return platform::executable_path().parent_path();
  }
  // read_symlink returns the whole target (the old fixed readlink buffer
  // truncated a long path silently)
  std::error_code ec;
  const auto target = std::filesystem::read_symlink(self, ec);
  if (ec || target.empty()) {
    return {};
  }
  return target.parent_path();
}

std::vector<std::filesystem::path> plugin_search_dirs()
{
  const auto* env = std::getenv("GTOPT_PLUGIN_DIR");
  const auto exe = exe_dir();
  if (sealed::active()) {
    // The install's plugin directory only; files verified at load.
    const auto& trusted = sealed::running_trusted_files();
    return sealed::plugin_search_dirs(
        env != nullptr ? env : "", exe, trusted ? &*trusted : nullptr);
  }
  // Closed by default (closed_runtime.hpp), like the LP solver plugins.
  return closed_plugin_search_dirs(exe);
}

}  // namespace plugin_detail

namespace
{

/// The sparse LU plugin kind (plugin_loader.hpp): a versioned table
/// `gtopt_sparse_lu_backend_v1()`; messages as before the shared loader.
struct SparseLuPluginKind
{
  static constexpr std::string_view label = "sparse LU plugin";
  static constexpr std::string_view prefix = "libgtopt_sparse_lu_";
  using Entry = PluginEntry;
  static constexpr const char* entry_symbol = k_plugin_entry;

  [[nodiscard]] static bool accepts(const Symbolic::Ops& ops) noexcept
  {
    return ops.abi == k_backend_abi;
  }

  [[nodiscard]] static std::string refusal_message(
      PluginLoadStage stage,
      const std::filesystem::path& path,
      std::string_view detail)
  {
    switch (stage) {
      case PluginLoadStage::insecure_location:
      case PluginLoadStage::trust:
        return std::format(
            "{} {}: {}", path.string(), k_plugin_refused_marker, detail);
      case PluginLoadStage::open:
        return std::format(
            "{}: {}",
            path.string(),
            detail.empty() ? std::string_view {"dlopen"} : detail);
      case PluginLoadStage::missing_symbol:
        return std::format("{}: no {}", path.string(), detail);
      case PluginLoadStage::abi_mismatch:
        return std::format("{}: ABI mismatch", path.string());
      default:
        return std::format("{}: {}", path.string(), detail);
    }
  }
};

using SparseLuLoader = PluginLoader<SparseLuPluginKind>;

}  // namespace

std::string plugin_preload_refusal(const std::filesystem::path& path)
{
  if (const auto why = insecure_plugin_location(path); !why.empty()) {
    return SparseLuPluginKind::refusal_message(
        PluginLoadStage::insecure_location, path, why);
  }
  if (const auto why = plugin_load::trust_problem(path); !why.empty()) {
    return SparseLuPluginKind::refusal_message(
        PluginLoadStage::trust, path, why);
  }
  const auto id = plugin_load::check_build_id(path, plugin_check_policy());
  if (id.decision.verdict == IntegrityVerdict::refuse) {
    return id.decision.message;
  }
  plugin_load::log_warning(id.decision);
  return {};
}

namespace
{

// Plugin handles are NEVER dlclose()d, accepted or refused, as in
// SolverRegistry (source/solver_registry.cpp): Symbolic / Numeric
// objects held by other statics may still call a plugin's free_*
// during static destruction, and some libraries a plugin pulls in
// (UCX libucm hooks mmap / munmap) crash once their .so is unmapped.
// gtopt-lu asks the probe at most once per backend; the OS reclaims the
// handles at exit.  This is also what `gtlu::ExternalBackendProbe`
// requires: a table stays valid for the whole process.

/// Pre-load checks, open, build tag, entry point and table ABI
/// (plugin_loader.hpp), then the backend id of the table.
[[nodiscard]] std::expected<const Symbolic::Ops*, std::string> load_plugin(
    const std::filesystem::path& path, Backend b)
{
  auto ops = SparseLuLoader::load(path, plugin_check_policy());
  if (!ops) {
    return std::unexpected(std::move(ops.error().message));
  }
  if ((*ops)->backend != b) {
    return std::unexpected(SparseLuPluginKind::refusal_message(
        PluginLoadStage::abi_mismatch, path, {}));
  }
  return *ops;
}

}  // namespace

namespace plugin_detail
{

gtlu::ExternalBackend probe_plugin(Backend b)
{
  gtlu::ExternalBackend out {};
  if (b != Backend::klu && b != Backend::superlu) {
    out.info.note = "not a plugin backend";
    return out;
  }
  const auto file = std::format(
      "libgtopt_sparse_lu_{}{}", backend_name(b), platform::plugin_suffix);
  for (const auto& dir : plugin_search_dirs()) {
    std::error_code ec;
    const auto path = std::filesystem::weakly_canonical(dir / file, ec);
    if (ec || !std::filesystem::is_regular_file(path, ec)) {
      continue;
    }
    const auto ops = load_plugin(path, b);
    if (!ops) {
      out.info.note = ops.error();
      continue;
    }
    out.ops = *ops;
    out.info.version = (*ops)->version != nullptr ? (*ops)->version() : "";
    out.info.location = path.string();
    out.info.note.clear();
    return out;
  }
  if (out.info.note.empty()) {
    // the plugin backends are opt-in at configure time: say how
    out.info.note = std::format(
        "{} not found (plugin search path); not built? reconfigure with "
        "-DGTOPT_SPARSE_LU_{}=ON",
        file,
        b == Backend::klu ? "KLU" : "SUPERLU");
  }
  return out;
}

}  // namespace plugin_detail

namespace
{

/// The probe handed to gtopt-lu: never throws (a failed search leaves
/// the backend unavailable, as a missing plugin would).
gtlu::ExternalBackend probe_noexcept(Backend b) noexcept
{
  try {
    return plugin_detail::probe_plugin(b);
  } catch (...) {
    return {};  // gtopt-lu notes "not provided by the host"
  }
}

}  // namespace

void install_plugin_backends() noexcept
{
  static std::once_flag once;
  try {
    std::call_once(once,
                   [] { gtlu::set_external_backend_probe(probe_noexcept); });
  } catch (...) {  // NOLINT(bugprone-empty-catch): call_once's system_error
    // the plugins stay unavailable; the builtin LU is unaffected
  }
}

Expected<SymbolicPtr> analyze(Backend backend,
                              Pattern pattern,
                              const Options& opts)
{
  install_plugin_backends();
  return gtlu::analyze(backend, std::move(pattern), opts);
}

std::vector<BackendInfo> available_backends()
{
  install_plugin_backends();
  return gtlu::available_backends();
}

bool is_available(Backend b)
{
  install_plugin_backends();
  return gtlu::is_available(b);
}

BackendInfo backend_info(Backend b)
{
  install_plugin_backends();
  return gtlu::backend_info(b);
}

}  // namespace gtopt::sparse_lu
