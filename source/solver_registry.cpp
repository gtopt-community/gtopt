/**
 * @file      solver_registry.cpp
 * @brief     Dynamic solver plugin registry implementation
 * @date      Sun Mar 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <expected>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>

#include <gtopt/build_info.hpp>
#include <gtopt/closed_runtime.hpp>
#include <gtopt/log_async.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/platform/dynlib.hpp>
#include <gtopt/platform/file_security.hpp>
#include <gtopt/platform/platform.hpp>
#include <gtopt/platform/posix_io.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/plugin_loader.hpp>
#include <gtopt/process_util.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/run_policy.hpp>
#include <gtopt/sealed_loader.hpp>
#include <gtopt/sealed_mode.hpp>
#include <gtopt/security_checks.hpp>
#include <gtopt/signal_manager.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/solver_unavailable_error.hpp>
#include <spdlog/details/null_mutex.h>
#include <spdlog/sinks/base_sink.h>

#if GTOPT_PLATFORM_POSIX
#  include <fcntl.h>
#  include <sys/wait.h>
#  include <unistd.h>
#  ifdef __linux__
#    include <sys/prctl.h>
#  endif
#endif

namespace gtopt
{

namespace
{

/// Resolve the directory containing the current executable.
std::filesystem::path exe_directory()
{
  // Linux: /proc/self/exe; macOS: _NSGetExecutablePath; Windows:
  // GetModuleFileNameW.
  return platform::executable_path().parent_path();
}

/// The plugin symbol @p name of @p handle (plugin_loader.hpp).
template<typename Fn>
[[nodiscard]] Fn plugin_symbol(void* handle, const char* name) noexcept
{
  return plugin_load::symbol<Fn>(handle, name);
}

/// Join a vector of strings with a separator.
std::string join_strings(const std::vector<std::string>& strs,
                         std::string_view sep)
{
  if (strs.empty()) {
    return {};
  }
  return std::ranges::fold_left(
      strs | std::views::drop(1),
      strs.front(),
      [sep](const std::string& a, const std::string& b)
      { return std::format("{}{}{}", a, sep, b); });
}

}  // namespace

SolverRegistry::SolverRegistry()
{
  // Backends linked into the executable (sealed build) come first.
  for (const auto& builtin : builtin_solver_plugins()) {
    register_builtin_plugin(builtin);
  }
  discover_default_paths();
  // Plugins are NOT loaded here — loading is deferred until a solver
  // is actually requested (lazy loading).
}

// Intentionally do NOT dlclose() plugin handles.
// Plugin code may still be referenced by SolverBackend instances
// whose destructors run during static destruction.  Closing the
// plugin library before those destructors would cause segfaults.
// The OS reclaims all resources on process exit anyway.
SolverRegistry::~SolverRegistry() = default;

namespace
{
/// Keep a plugin that was opened but not registered mapped for the life of
/// the process (the handle is leaked on purpose, like every registered one).
/// Opening it ran the initialisers of its whole dependency tree, which may
/// install process-wide hooks: UCX's libucm (pulled in by the MPI stack a
/// SCIP build links) patches dlopen/mmap and keeps pointers into libraries
/// that dlclose() would unmap, so the next dlopen jumped into freed text
/// and `gtopt --solvers` died with SIGSEGV after refusing a stale plugin.
void keep_unregistered_plugin_loaded(void* handle) noexcept
{
  static_cast<void>(handle);
}
}  // namespace

// The integrity policy is process-wide and shared by every plugin kind
// (plugin_loader.hpp); the SolverRegistry statics keep their API.
void SolverRegistry::set_plugin_check_mode(
    std::optional<PluginCheckMode> mode) noexcept
{
  gtopt::set_plugin_check_mode(mode);
}

PluginIntegrityPolicy SolverRegistry::plugin_check_policy()
{
  return gtopt::plugin_check_policy();
}

std::pair<PluginCheckMode, PluginCheckSource>
SolverRegistry::effective_plugin_check()
{
  return gtopt::effective_plugin_check();
}

SolverRegistry& SolverRegistry::instance()
{
  static SolverRegistry registry;
  return registry;
}

void SolverRegistry::discover_default_paths()
{
  const auto* env = std::getenv("GTOPT_PLUGIN_DIR");
  const bool has_env = env != nullptr && *env != '\0';
  const auto exe_dir = exe_directory();

  // Sealed gtopt: the install's own plugin directory only (every file is
  // verified against the signed install manifest when it is loaded);
  // $GTOPT_PLUGIN_DIR counts only when it lies inside the install.
  if (sealed::active()) {
    const auto& trusted = sealed::running_trusted_files();
    for (const auto& dir : sealed::plugin_search_dirs(
             has_env ? env : "", exe_dir, trusted ? &*trusted : nullptr))
    {
      discover_plugins(dir);
    }
    return;
  }

  // Production mode: one pinned directory, nothing from the environment.
  if (plugin_trust_mode_from_env() == PluginTrustMode::strict) {
    const auto pinned = pinned_plugin_directory(exe_dir);
    if (has_env) {
      SPDLOG_WARN(
          "plugin trust 'strict': ignoring $GTOPT_PLUGIN_DIR={}; plugins load "
          "only from {}",
          env,
          pinned.string());
    }
    SPDLOG_INFO("plugin trust 'strict': plugin directory pinned to {}",
                pinned.string());
    if (!pinned.empty()) {
      discover_plugins(pinned);
    }
    return;
  }

  // Closed by default (closed_runtime.hpp): $GTOPT_PLUGIN_DIR first, then
  // <prefix>/lib/gtopt/plugins for an install or the exe-relative
  // build-tree directories; a directory outside this gtopt's own tree only
  // with --allow-external-plugins.
  for (const auto& dir : closed_plugin_search_dirs(exe_dir)) {
    discover_plugins(dir);
  }
}

void SolverRegistry::discover_plugins(const std::filesystem::path& dir)
{
  // Match libgtopt_solver_*<plugin_suffix> — record paths for lazy loading
  // (duplicates by canonical path are skipped).
  auto found = plugin_load::discover(dir,
                                     "libgtopt_solver_",
                                     platform::plugin_suffix,
                                     m_pending_paths_,
                                     &m_searched_dirs_);
  std::ranges::move(found, std::back_inserter(m_pending_paths_));
}

namespace
{

/// Log a non-ok integrity decision at the matching level.
void log_decision(const IntegrityDecision& d)
{
  if (d.message.empty()) {
    return;
  }
  if (d.verdict == IntegrityVerdict::refuse) {
    SPDLOG_ERROR("{}", d.message);
  } else if (d.verdict == IntegrityVerdict::warn) {
    SPDLOG_WARN("{}", d.message);
  }
}

/// INFO lines under "Loaded solver plugin": the plugin's own identity and,
/// per solver, the solver library actually in use.
void log_plugin_identity(const PluginReport& report,
                         const std::vector<std::string>& solver_names)
{
  SPDLOG_INFO("    build-id {} (manifest: {}), build tag {} ({})",
              report.build_id.empty() ? std::string("none")
                                      : short_build_id(report.build_id),
              report.build_id_check.status,
              report.build_tag.empty() ? std::string("none") : report.build_tag,
              report.build_tag_check.status);
  for (const auto& lib : report.solvers) {
    if (!std::ranges::contains(solver_names, lib.solver)) {
      continue;
    }
    SPDLOG_INFO("    {}: {}", lib.solver, describe_solver_library(lib));
  }
}

}  // namespace

bool SolverRegistry::verify_plugin_file(const std::filesystem::path& path,
                                        const PluginIntegrityPolicy& policy,
                                        PluginReport& report)
{
  report.path = path;
  auto id = plugin_load::check_build_id(path, policy);
  if (!id.elf_read) {
    // Not a readable ELF: dlopen will fail with its own, clearer error.
    SPDLOG_DEBUG("Plugin identity not checked: {}", id.elf_error);
    return true;
  }
  report.build_id = std::move(id.build_id);
  report.build_id_check = std::move(id.decision);
  log_decision(report.build_id_check);
  if (report.build_id_check.verdict == IntegrityVerdict::refuse) {
    m_load_errors_.push_back(report.build_id_check.message);
    return false;
  }
  return true;
}

namespace
{

/// Fill @p lib's library description / build id from the plugin's
/// optional `gtopt_solver_library_detail`.  Same bounded-write contract
/// as `gtopt_solver_build_info`; an unknown struct_version or a missing
/// entry point leaves both empty (informative only, never a refusal).
void read_library_detail(solver_plugin_library_detail_fn detail_fn,
                         SolverLibraryReport& lib)
{
  if (detail_fn == nullptr) {
    return;
  }
  SolverLibraryDetail detail {};
  const int version =
      detail_fn(lib.solver.c_str(), &detail, static_cast<int>(sizeof detail));
  if (!versioned_layout_known(version, k_solver_library_detail_version)) {
    return;
  }
  lib.library_description = read_c_text(detail.description);
  lib.library_build = read_c_text(detail.build);
}

}  // namespace

void SolverRegistry::verify_loaded_plugin(void* handle,
                                          const std::filesystem::path& path,
                                          const PluginIntegrityPolicy& policy,
                                          std::vector<std::string>& names,
                                          PluginReport& report)
{
  // ── Build tag: same gtopt build as this binary? ──
  report.build_tag_check =
      plugin_load::check_build_tag(handle, path, policy, &report.build_tag);
  log_decision(report.build_tag_check);
  if (report.build_tag_check.verdict == IntegrityVerdict::refuse) {
    m_load_errors_.push_back(report.build_tag_check.message);
    names.clear();
    return;
  }

  // ── Solver library: compiled vs runtime version, real path ──
  auto* info_fn = plugin_symbol<solver_plugin_build_info_fn>(
      handle, "gtopt_solver_build_info");
  // Optional: the solver release this gtopt pins (e.g. HiGHS 1.16.0).
  auto* pin_fn = plugin_symbol<solver_plugin_version_pin_fn>(
      handle, "gtopt_solver_version_pin");
  // Optional: the solver library's own description of its build
  // (`gtopt --version` / `--solvers`; informative, never refused).
  auto* detail_fn = plugin_symbol<solver_plugin_library_detail_fn>(
      handle, "gtopt_solver_library_detail");
  // Optional: identity of the shared libraries the plugin was linked
  // against (build-time record), for the solver-library identity check.
  auto* linked_fn = plugin_symbol<solver_plugin_linked_libraries_fn>(
      handle, "gtopt_plugin_linked_libraries");
  std::optional<std::vector<LinkedLibraryRecord>> linked;
  if (linked_fn != nullptr) {
    int version = 0;
    const SolverLinkedLibrary* rows = nullptr;
    const int count = linked_fn(&version, &rows);
    if (version >= 1 && rows != nullptr && count >= 0) {
      const auto str = [](const char* p)
      { return std::string(p != nullptr ? p : ""); };
      linked.emplace();
      for (const auto& row : std::span(rows, static_cast<std::size_t>(count))) {
        linked->push_back(LinkedLibraryRecord {
            .soname = str(row.soname),
            .build_id = str(row.build_id),
            .sha256 = str(row.sha256),
            .path = str(row.path),
        });
      }
    }
  }
  const char* llp_env = std::getenv("LD_LIBRARY_PATH");
  const char* preload_env = std::getenv("LD_PRELOAD");

  std::error_code ec;
  const auto plugin_canon = std::filesystem::weakly_canonical(path, ec);
  const auto plugin_elf = read_elf_identity(path);

  std::erase_if(
      names,
      [&](const std::string& solver)
      {
        SolverLibraryReport lib {.solver = solver};
        SolverBuildInfo info {};
        // Mach-O install name of the mapped image ("" on ELF: DT_SONAME
        // is read from the file below).
        std::string library_soname;
        // The host's own POD size: the plugin writes at most this many
        // bytes, so its (possibly newer, larger) struct can never
        // overflow our buffer (audit 2026-12, P1 — the write is bounded
        // on the plugin side by `versioned_pod_write`).
        int info_version = 0;
        if (info_fn != nullptr) {
          info_version =
              info_fn(solver.c_str(), &info, static_cast<int>(sizeof info));
        }
        if (info_version == 0) {
          // Not reported for this solver (the plugin predates the entry
          // point or does not know the name): the loaded solver library
          // cannot be verified.
          lib.version_check = integrity_finding(
              "unknown",
              std::format("Plugin {} does not report solver-library "
                          "versions for '{}' (built by an older gtopt); "
                          "the loaded solver library cannot be verified.",
                          path.string(),
                          solver),
              policy);
        } else if (!versioned_layout_known(info_version,
                                           k_solver_build_info_version))
        {
          // A struct_version outside 1..k_solver_build_info_version means
          // the plugin was built against gtopt headers this host does not
          // have: refuse instead of reading fields of an unknown layout.
          lib.version_check = integrity_finding(
              "unknown-build-info-version",
              std::format("Plugin {} reports solver '{}' with an unknown "
                          "SolverBuildInfo struct_version {} (this gtopt "
                          "knows 1..{}): it was built against newer gtopt "
                          "headers and must be rebuilt against this gtopt.",
                          path.string(),
                          solver,
                          info_version,
                          k_solver_build_info_version),
              policy);
        } else {
          lib.reported = true;
          lib.compiled = {
              .major = info.compiled_major,
              .minor = info.compiled_minor,
              .patch = info.compiled_patch,
          };
          lib.runtime = {
              .major = info.runtime_major,
              .minor = info.runtime_minor,
              .patch = info.runtime_patch,
          };
          if (const auto obj = find_loaded_object(info.library_anchor)) {
            lib.library_path = obj->path;
            lib.library_build_id = obj->build_id;
            library_soname = obj->soname;
            lib.statically_linked = (obj->path == plugin_canon);
          }

          lib.version_check = check_solver_version(solver,
                                                   lib.compiled,
                                                   lib.runtime,
                                                   lib.statically_linked,
                                                   lib.library_path.string(),
                                                   policy);
        }

        // Shadowing: would the plugin's own RUNPATH have picked another
        // file?  (LD_LIBRARY_PATH beats DT_RUNPATH, and an already-loaded
        // library with the same soname is reused.)
        if (!lib.statically_linked && !lib.library_path.empty() && plugin_elf) {
          if (const auto lib_elf = read_elf_identity(lib.library_path)) {
            const auto expected =
                resolve_in_runpath(lib_elf->soname,
                                   plugin_elf->runpath,
                                   plugin_canon.parent_path());
            if (expected != lib.library_path) {
              lib.runpath_library = expected;
            }
          }
        }
        const char* llp = std::getenv("LD_LIBRARY_PATH");
        lib.shadow_check = check_runpath_shadowing(solver,
                                                   lib.library_path,
                                                   lib.runpath_library,
                                                   llp != nullptr ? llp : "",
                                                   policy);

        // Pin: is the runtime library the release this gtopt pins?  Same
        // bounded-write contract as gtopt_solver_build_info: the plugin
        // writes at most sizeof(our POD) bytes and reports its own
        // struct_version; anything outside 1..k_solver_version_pin_version
        // is refused instead of read.
        SolverVersionPin pin {};
        int pin_version = 0;
        if (pin_fn != nullptr) {
          pin_version =
              pin_fn(solver.c_str(), &pin, static_cast<int>(sizeof pin));
        }
        // 0 = no pin for this solver (not pinned, or unknown name) — the
        // normal case; outside 1..k_solver_version_pin_version = a plugin
        // built against newer headers, refused instead of read.
        if (pin_version != 0
            && !versioned_layout_known(pin_version,
                                       k_solver_version_pin_version))
        {
          lib.pin_check = integrity_finding(
              "unknown-pin-version",
              std::format("Plugin {} reports solver '{}' with an unknown "
                          "SolverVersionPin struct_version {} (this gtopt "
                          "knows 1..{}): it was built against newer gtopt "
                          "headers and must be rebuilt against this gtopt.",
                          path.string(),
                          solver,
                          pin_version,
                          k_solver_version_pin_version),
              policy);
        } else if (pin_version > 0) {
          lib.pinned = {
              .major = pin.pinned_major,
              .minor = pin.pinned_minor,
              .patch = pin.pinned_patch,
          };
          lib.pin_built_allow_unpinned = pin.allow_unpinned != 0;
        }
        const VersionPinOverrides overrides {
            .built_allow_unpinned = lib.pin_built_allow_unpinned,
            .env_allow_unpinned = solver_allow_unpinned_from_env(solver),
        };

        // Identity: is the mapped solver library the one the plugin was
        // linked against?  (Build-id / SHA-256, not the self-reported
        // version, so a fake reporting "1.16.0" is caught.)
        LoadedLibraryIdentity loaded {
            .path = lib.library_path,
            .build_id = lib.library_build_id,
            .ld_library_path = llp_env != nullptr ? llp_env : "",
            .ld_preload = preload_env != nullptr ? preload_env : "",
        };
        if (!lib.statically_linked && !loaded.path.empty() && linked) {
          if (const auto elf = read_elf_identity(loaded.path)) {
            loaded.soname = elf->soname;
          } else {
            loaded.soname = library_soname;
          }
          if (const auto* rec = match_linked_library(*linked, loaded)) {
            lib.expected_library_path = rec->path;
            // The record carries a SHA-256 when the library had no
            // build-id, or always under GTOPT_SOLVER_LIB_FULL_HASH=ON:
            // hash the file of the object actually mapped.  With a
            // build-id to compare, that extra full-file hash is a costly
            // check (security_checks=full only); without one it IS the
            // identity check and always runs.
            const bool hash_needed = !rec->sha256.empty()
                && (rec->build_id.empty() || costly_security_checks_enabled());
            loaded.sha256_skipped = !rec->sha256.empty() && !hash_needed;
            if (hash_needed) {
              const auto t0 = std::chrono::steady_clock::now();
              loaded.sha256 = sha256_file(loaded.path);
              const auto ms = std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - t0)
                                  .count();
              SPDLOG_INFO("    {}: sha256 of {} in {:.1f} ms",
                          solver,
                          loaded.path.string(),
                          ms);
            }
          }
        }
        // (The identity check ignores overrides.built_allow_unpinned.)
        lib.identity_check =
            check_solver_library_identity(solver,
                                          linked ? &*linked : nullptr,
                                          loaded,
                                          lib.statically_linked,
                                          overrides,
                                          policy);

        if (lib.pinned.known()) {
          lib.pin_check = check_solver_version_pin(solver,
                                                   lib.pinned,
                                                   lib.runtime,
                                                   lib.library_path.string(),
                                                   overrides,
                                                   policy);
        }

        if (lib.version_check.verdict == IntegrityVerdict::ok
            && !lib.version_check.message.empty())
        {
          SPDLOG_INFO("    {}", lib.version_check.message);
        }
        log_decision(lib.shadow_check);
        log_decision(lib.version_check);
        log_decision(lib.pin_check);
        log_decision(lib.identity_check);
        bool refused = false;
        for (const auto* check : {&lib.version_check,
                                  &lib.shadow_check,
                                  &lib.pin_check,
                                  &lib.identity_check})
        {
          if (check->verdict == IntegrityVerdict::refuse) {
            refused = true;
            m_load_errors_.push_back(
                std::format("Plugin {}: {}", path.string(), check->message));
          }
        }
        read_library_detail(detail_fn, lib);
        if (!lib.library_description.empty()) {
          SPDLOG_INFO("    {}: {}", solver, lib.library_description);
        }
        report.solvers.push_back(std::move(lib));
        return refused;
      });
}

namespace
{

/// The plugin allow-list (`$GTOPT_PLUGIN_ALLOWLIST`), shared with the
/// NLP / sparse LU / oracle loaders (plugin_integrity.hpp).
const std::expected<std::vector<PluginAllowEntry>, std::string>*
plugin_allowlist()
{
  return plugin_allowlist_from_env();
}

}  // namespace

bool SolverRegistry::register_builtin_plugin(const BuiltinSolverPlugin& plugin)
{
  const std::scoped_lock lock(m_mutex_);
  if (const auto why = builtin_plugin_problem(plugin); !why.empty()) {
    SPDLOG_ERROR("{}", why);
    m_load_errors_.push_back(why);
    return false;
  }
  std::string plugin_name = plugin.name();
  if (std::ranges::any_of(m_plugins_,
                          [&](const PluginHandle& p)
                          { return p.plugin_name == plugin_name; }))
  {
    SPDLOG_DEBUG("built-in solver backend '{}' already registered",
                 plugin_name);
    return false;
  }
  std::vector<std::string> solver_names;
  for (const auto* names = plugin.solver_names(); *names != nullptr; ++names) {
    solver_names.emplace_back(*names);
  }
  SPDLOG_DEBUG("built-in solver backend '{}' (solvers: {})",
               plugin_name,
               join_strings(solver_names, ", "));
  PluginReport report;
  report.plugin_name = plugin_name;
  report.path = "<built-in>";
  report.sha256_skipped = true;
  report.build_tag = build_info().build_tag;
  report.build_tag_check = IntegrityDecision {
      .verdict = IntegrityVerdict::ok,
      .status = "built-in",
      .message = {},
  };
  m_plugins_.push_back(PluginHandle {
      .dl_handle = nullptr,
      .create_fn = plugin.create,
      .infinity_fn = plugin.infinity,
      .resource_desc_fn = plugin.resource_descriptor,
      .shutdown_fn = nullptr,
      .plugin_name = std::move(plugin_name),
      .solver_names = std::move(solver_names),
      .report = std::move(report),
  });
  m_sos2_cache_.clear();
  return true;
}

bool SolverRegistry::unregister_builtin_plugin(std::string_view plugin_name)
{
  const std::scoped_lock lock(m_mutex_);
  const auto removed = std::erase_if(
      m_plugins_,
      [plugin_name](const PluginHandle& p)
      { return p.dl_handle == nullptr && p.plugin_name == plugin_name; });
  m_sos2_cache_.clear();
  return removed > 0;
}

bool SolverRegistry::load_plugin(const std::filesystem::path& path)
{
  // Identity of the plugin file BEFORE any check below reads it
  // (sha256, build-id, policy, manifest): `plugin_load::open` refuses a
  // file swapped between these checks and its dlopen (audit 2026-12, P1
  // — the verify→dlopen TOCTOU the sealed loader never had).
  const auto before = plugin_load::snapshot_plugin_file(path);
  // A sealed gtopt loads only files of its signed install manifest: an
  // unlisted file (or one on an insecure path) is refused here, before
  // any check below opens or parses it.  The content hash is verified at
  // dlopen, from the descriptor that is loaded.
  if (sealed::active()) {
    if (const auto why = sealed::running_listing_problem(path); !why.empty()) {
      const auto msg = sealed::load_refusal("solver plugin", path, why);
      SPDLOG_ERROR("{}", msg);
      m_load_errors_.push_back(msg);
      return false;
    }
  }
  // A plugin anyone may replace is never loaded.
  if (const auto why = insecure_plugin_location(path); !why.empty()) {
    const auto msg =
        std::format("Refusing to load plugin {}: {}", path.string(), why);
    SPDLOG_WARN("{}", msg);
    m_load_errors_.push_back(msg);
    return false;
  }
  // Production mode: only files root or this user owns, not writable by
  // group or others (the same for their directory).
  if (plugin_trust_mode_from_env() == PluginTrustMode::strict) {
#if GTOPT_PLATFORM_POSIX
    const unsigned euid = ::geteuid();
#else
    const unsigned euid = 0;  // Windows: owner / DACL rule instead
#endif
    if (const auto why = plugin_ownership_problem(path, euid); !why.empty()) {
      const auto msg =
          std::format("Refusing to load plugin {} (plugin trust 'strict'): {}",
                      path.string(),
                      why);
      SPDLOG_ERROR("{}", msg);
      m_load_errors_.push_back(msg);
      return false;
    }
  }

  // Content hash BEFORE dlopen: logged, kept in the report (and the run's
  // solver_status.json), checked against the allow-list when one is set.
  // A full-file SHA-256 per plugin (tens of MB) is a costly check: it runs
  // under security_checks=full, and always when an allow-list needs it.
  PluginReport report;
  const auto* allow = plugin_allowlist();
  if (allow != nullptr || costly_security_checks_enabled()) {
    report.sha256 = sha256_file(path);
    SPDLOG_INFO(
        "loading solver plugin {} (sha256 {})",
        path.string(),
        report.sha256.empty() ? std::string {"unreadable"} : report.sha256);
  } else {
    report.sha256_skipped = true;
    SPDLOG_INFO(
        "loading solver plugin {} (sha256 not computed: security checks "
        "light)",
        path.string());
  }
  if (allow != nullptr) {
    if (!allow->has_value()) {
      const auto msg = std::format(
          "Refusing to load plugin {}: {}", path.string(), allow->error());
      SPDLOG_ERROR("{}", msg);
      m_load_errors_.push_back(msg);
      return false;
    }
    const auto d = check_plugin_allowlist(path, report.sha256, **allow);
    if (d.verdict == IntegrityVerdict::refuse) {
      SPDLOG_ERROR("{}", d.message);
      m_load_errors_.push_back(d.message);
      return false;
    }
  }

  // Identity check BEFORE dlopen: a .so that does not match its build-id
  // manifest never gets to run its static initialisers.
  const auto policy = plugin_check_policy();
  if (!verify_plugin_file(path, policy, report)) {
    return false;
  }

  // Signed run policy: a plugin whose hash the policy does not allow is
  // refused before dlopen runs any of its code.
  if (auto allowed = PolicyGuard::instance().check_plugin(path); !allowed) {
    const auto msg = std::format(
        "Refusing to load plugin {}: {}", path.string(), allowed.error());
    SPDLOG_ERROR("{}", msg);
    m_load_errors_.push_back(msg);
    return false;
  }

  // Run manifest: the plugin file is recorded (and, with the manifest
  // on, hashed) before dlopen runs any of its code.
  RunManifest::instance().record_process_input(manifest_role::solver_plugin,
                                               path);

  // dlopen with RTLD_LOCAL so symbols don't leak between plugins.
  // Sealed: verified against the install manifest and loaded from the
  // verified descriptor (include/gtopt/sealed_loader.hpp).
  auto opened = plugin_load::open(path, before);
  if (!opened) {
    if (opened.error().sealed) {
      const auto msg =
          sealed::load_refusal("solver plugin", path, opened.error().detail);
      SPDLOG_ERROR("{}", msg);
      m_load_errors_.push_back(msg);
      return false;
    }
    const auto& err = opened.error().detail;
    const auto msg = std::format("Failed to load plugin {}: {}",
                                 path.string(),
                                 err.empty() ? std::string {"unknown"} : err);
    SPDLOG_WARN("{}", msg);
    m_load_errors_.push_back(msg);
    return false;
  }
  void* handle = *opened;
  if (sealed::active()) {
    SPDLOG_INFO(
        "sealed: solver plugin {} verified against the install "
        "manifest",
        path.string());
  }

  // Resolve required symbols (see `plugin_symbol`).
  auto* name_fn =
      plugin_symbol<solver_plugin_name_fn>(handle, "gtopt_plugin_name");
  auto* names_fn =
      plugin_symbol<solver_plugin_names_fn>(handle, "gtopt_solver_names");
  auto* factory_fn =
      plugin_symbol<solver_backend_factory_fn>(handle, "gtopt_create_backend");

  if (name_fn == nullptr || names_fn == nullptr || factory_fn == nullptr) {
    const auto msg =
        std::format("Plugin {} missing required symbols", path.string());
    SPDLOG_WARN("{}", msg);
    m_load_errors_.push_back(msg);
    keep_unregistered_plugin_loaded(handle);
    return false;
  }

  // Optional symbol: `gtopt_solver_infinity` lets the registry expose
  // the solver's +infinity value without instantiating a backend.
  // Plugins built before this entry existed report nullptr; callers
  // fall back to instance-level query.
  auto* infinity_fn =
      plugin_symbol<solver_plugin_infinity_fn>(handle, "gtopt_solver_infinity");

  // Optional symbol: `gtopt_solver_resource_descriptor` declares the
  // solver's resource class (CPU vs GPU) + estimated per-solve VRAM so the
  // work-pool admission layer can classify tasks before dispatch.  Plugins
  // that don't export it (all CPU solvers) report nullptr — treated as
  // CPU-class, today's behaviour.
  auto* resource_desc_fn = plugin_symbol<solver_plugin_resource_desc_fn>(
      handle, "gtopt_solver_resource_descriptor");

  // Optional symbol: `gtopt_plugin_shutdown` releases solver-global worker
  // threads before process exit (see `solver_plugin_shutdown_fn`).
  auto* shutdown_fn = platform::dynlib_function<solver_plugin_shutdown_fn>(
      handle, "gtopt_plugin_shutdown");

  // Check ABI version compatibility.  Plugins built against a different
  // SolverBackend vtable layout would crash at runtime; reject them
  // early with a clear diagnostic instead.
  auto* abi_fn = plugin_symbol<solver_plugin_abi_version_fn>(
      handle, "gtopt_plugin_abi_version");
  const int plugin_abi = (abi_fn != nullptr) ? abi_fn() : 0;
  if (plugin_abi != k_solver_abi_version) {
    const auto msg = std::format(
        "Plugin {} ABI version mismatch: plugin={}, expected={}. "
        "Rebuild the plugin against the current gtopt headers.",
        path.string(),
        plugin_abi,
        k_solver_abi_version);
    SPDLOG_ERROR("{}", msg);
    m_load_errors_.push_back(msg);
    keep_unregistered_plugin_loaded(handle);
    return false;
  }

  // Optional symbol: `gtopt_solver_set_interrupt_flag` receives the
  // process-wide solve-interrupt word (signal manager: a stop request
  // during a monolithic solve).  Plugins without it simply finish the
  // running solve before the stop takes effect.
  if (auto* interrupt_fn = plugin_symbol<solver_plugin_set_interrupt_fn>(
          handle, "gtopt_solver_set_interrupt_flag");
      interrupt_fn != nullptr)
  {
    interrupt_fn(solver_interrupt_word());
  }
  // Optional symbol: `gtopt_solver_interrupt_notify` is called whenever
  // the interrupt word is raised, for backends that must be stopped from
  // outside their solve (MindOpt, SCIP).  Plugins are
  // never unloaded, so the pointer stays valid.
  if (auto* notify_fn = plugin_symbol<solver_plugin_interrupt_notify_fn>(
          handle, "gtopt_solver_interrupt_notify");
      notify_fn != nullptr && !add_solver_interrupt_notifier(notify_fn))
  {
    SPDLOG_WARN(
        "Plugin {}: interrupt notifier not registered (table of {} full); "
        "a stop request reaches its running solve only at its end",
        path.string(),
        max_solver_interrupt_notifiers);
  }

  // Check for duplicate plugin name
  const std::string plugin_name = name_fn();
  for (const auto& existing : m_plugins_) {
    if (existing.plugin_name == plugin_name) {
      SPDLOG_DEBUG("Plugin '{}' already loaded, skipping {}",
                   plugin_name,
                   path.string());
      keep_unregistered_plugin_loaded(handle);
      return false;
    }
  }

  // Collect solver names
  std::vector<std::string> solver_names;
  for (const auto* names = names_fn(); *names != nullptr; ++names) {
    solver_names.emplace_back(*names);
  }

  // Indent two spaces so the message sits under the "Building LP model"
  // section when plugin loading is triggered as a side effect of LP build.
  SPDLOG_INFO("  Loaded solver plugin '{}' from {} (solvers: {})",
              plugin_name,
              path.string(),
              join_strings(solver_names, ", "));
  report.plugin_name = plugin_name;
  verify_loaded_plugin(handle, path, policy, solver_names, report);
  if (solver_names.empty()) {
    keep_unregistered_plugin_loaded(handle);
    return false;
  }
  log_plugin_identity(report, solver_names);

  m_plugins_.push_back(PluginHandle {
      .dl_handle = handle,
      .create_fn = factory_fn,
      .infinity_fn = infinity_fn,  // may be nullptr (older plugins)
      .resource_desc_fn = resource_desc_fn,  // may be nullptr (CPU solvers)
      .shutdown_fn = shutdown_fn,  // may be nullptr (no global threads)
      .plugin_name = plugin_name,
      .solver_names = std::move(solver_names),
      .report = std::move(report),
  });

  return true;
}

// ── Plugin-level infinity query ─────────────────────────────────────────────

std::optional<double> SolverRegistry::plugin_infinity(
    std::string_view solver_name)
{
  // Resolve empty solver_name to the default solver (loads its plugin
  // as a side effect via default_solver()).  This matches the
  // convention in `LinearInterface`'s default-solver constructor.
  std::string resolved;
  if (solver_name.empty()) {
    resolved = std::string(default_solver());
    solver_name = resolved;
  } else {
    // Ensure the plugin providing this solver is loaded.
    const std::scoped_lock lock(m_mutex_);
    if (!has_solver_unlocked(solver_name)) {
      ensure_solver_loaded(solver_name);
    }
  }

  const std::scoped_lock lock(m_mutex_);
  for (const auto& plugin : m_plugins_) {
    for (const auto& sn : plugin.solver_names) {
      if (sn == solver_name) {
        if (plugin.infinity_fn != nullptr) {
          // Plugin built with the new entry point — fast path.
          return plugin.infinity_fn(std::string(solver_name).c_str());
        }
        // Older plugin without the entry point.  Caller falls back
        // to creating a backend instance and calling infinity().
        return std::nullopt;
      }
    }
  }
  return std::nullopt;
}

// ── Plugin-level resource-descriptor query ─────────────────────────────────

std::optional<SolverResourceDescriptor> SolverRegistry::resource_descriptor(
    std::string_view solver_name)
{
  // Same resolution convention as plugin_infinity(): empty name means the
  // process default solver; otherwise lazily load the providing plugin.
  std::string resolved;
  if (solver_name.empty()) {
    resolved = std::string(default_solver());
    solver_name = resolved;
  } else {
    const std::scoped_lock lock(m_mutex_);
    if (!has_solver_unlocked(solver_name)) {
      ensure_solver_loaded(solver_name);
    }
  }

  const std::scoped_lock lock(m_mutex_);
  for (const auto& plugin : m_plugins_) {
    for (const auto& sn : plugin.solver_names) {
      if (sn == solver_name) {
        if (plugin.resource_desc_fn == nullptr) {
          return std::nullopt;  // CPU solver / older plugin — CPU-class
        }
        SolverResourceDescriptor desc {};
        const int version =
            plugin.resource_desc_fn(std::string(solver_name).c_str(), &desc);
        if (version <= 0) {
          return std::nullopt;  // plugin doesn't know this solver name
        }
        return desc;
      }
    }
  }
  return std::nullopt;
}

bool SolverRegistry::is_gpu_backed(std::string_view solver_name)
{
  const auto desc = resource_descriptor(solver_name);
  return desc.has_value()
      && desc->resource_class == static_cast<int>(ResourceClass::gpu);
}

namespace
{

/// Post-fork stderr sink: formats under a `null_mutex` (the fork child is
/// single-threaded) and writes with a raw `::write(2, ...)`.  Unlike
/// `stderr_color_sink_mt` it takes neither spdlog's static console mutex
/// nor the `stderr` `FILE*` lock — both are process-wide and may have been
/// held by another parent thread at `fork()` time, which would leave the
/// child blocked in `futex_wait` forever.
class Fd2Sink final
    : public spdlog::sinks::base_sink<spdlog::details::null_mutex>
{
protected:
  void sink_it_(const spdlog::details::log_msg& msg) override
  {
    spdlog::memory_buf_t buf;
    formatter_->format(msg, buf);
    const char* data = buf.data();
    auto left = buf.size();
    while (left > 0) {
      const auto n = platform::write_fd(2, data, left);
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        return;  // best effort
      }
      data += n;  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
      left -= static_cast<std::size_t>(n);
    }
  }

  void flush_() override {}
};

/// Compile-time ThreadSanitizer detection (GCC defines
/// `__SANITIZE_THREAD__`; Clang exposes `__has_feature(thread_sanitizer)`).
#ifdef __SANITIZE_THREAD__
constexpr bool k_tsan_build = true;
#elifdef __has_feature
#  if __has_feature(thread_sanitizer)
constexpr bool k_tsan_build = true;
#  else
constexpr bool k_tsan_build = false;
#  endif
#else
constexpr bool k_tsan_build = false;
#endif

/// Exit codes of the solver-validation probe (`run_solver_probe`); see
/// `gtopt::solver_probe` in solver_registry.hpp.
constexpr int probe_ok = solver_probe::ok;
constexpr int probe_failed = solver_probe::failed;
constexpr int probe_not_optimal = solver_probe::not_optimal;
constexpr int probe_license = solver_probe::license;
#if GTOPT_PLATFORM_POSIX
// only the fork child exits with it (the parent died first)
constexpr int probe_orphan = solver_probe::orphan;
#endif
constexpr int probe_unavailable = solver_probe::unavailable;

/// Longest probe failure message passed from the fork child to the parent.
constexpr std::size_t probe_what_max = 480;

/// Keep the exception text @p msg in @p what (best effort, never throws).
void set_probe_what(std::string& what, std::string_view msg) noexcept
{
  try {
    what.assign(msg.substr(0, probe_what_max));
  } catch (...) {  // NOLINT(bugprone-empty-catch) best effort
  }
}

/// Create a backend for @p solver_name and solve a 1x1 LP end-to-end
/// (min x s.t. x >= 1, 0 <= x <= 10).  Catches both vtable ABI mismatches
/// and solvers that can be created but crash while solving.  Runs in the
/// fork child (default) or in-process (ThreadSanitizer builds).  On an
/// exception its message is left in @p what, so the parent can say *why*
/// a solver was dropped (e.g. a thread that could not be created on a
/// loaded host) instead of a bare exit code.
[[nodiscard]] int run_solver_probe(solver_backend_factory_fn create_fn,
                                   const std::string& solver_name,
                                   std::string& what) noexcept
{
#ifdef GTOPT_TEST_HOOKS
  // TEST-ONLY: GTOPT_TEST_FAIL_SOLVER_PROBE=<solver> makes the probe of
  // that solver fail, so the strict-trust tests can exercise a probe
  // failure end to end (compiled out of Release builds).
  if (const char* v = std::getenv("GTOPT_TEST_FAIL_SOLVER_PROBE");
      v != nullptr && solver_name == v)
  {
    set_probe_what(what, "forced by GTOPT_TEST_FAIL_SOLVER_PROBE");
    return probe_failed;
  }
#endif
  try {
    const std::unique_ptr<SolverBackend> backend {
        create_fn(solver_name.c_str()),
    };
    if (!backend) {
      set_probe_what(what, "the plugin returned no backend");
      return probe_failed;
    }
    // Step 1: exercise basic vtable accessors.
    (void)backend->solver_name();
    const auto inf = backend->infinity();

    // Step 2: solve a minimal LP to confirm the solver works end-to-end.
    const int nc = 1;
    const int nr = 1;
    const std::array<int, 2> matbeg {0, 1};
    const std::array<int, 1> matind {0};
    const std::array<double, 1> matval {1.0};
    const std::array<double, 1> collb {0.0};
    const std::array<double, 1> colub {10.0};
    const std::array<double, 1> objv {1.0};
    const std::array<double, 1> rowlb {1.0};
    const std::array<double, 1> rowub {inf};
    backend->load_problem(nc,
                          nr,
                          matbeg.data(),
                          matind.data(),
                          matval.data(),
                          collb.data(),
                          colub.data(),
                          objv.data(),
                          rowlb.data(),
                          rowub.data());
    backend->initial_solve();
    return backend->is_proven_optimal() ? probe_ok : probe_not_optimal;
  } catch (const std::exception& e) {
    // Licensed backends (gurobi, mindopt) throw from their constructor
    // when no license is reachable, and hardware-bound backends (cuOpt
    // with no GPU) throw `SolverUnavailableError` — report those with
    // distinct, definitive codes so the caller logs an honest skip
    // instead of the ABI-mismatch diagnostic.
    set_probe_what(what, e.what());
    return solver_probe::classify_exception(e);
  } catch (...) {
    set_probe_what(what, "unknown exception");
    return probe_failed;
  }
}

#if GTOPT_PLATFORM_POSIX
/// Run `run_solver_probe` on a NEW thread of the fork child and wait for
/// it.
///
/// `fork()` copies the forking thread's thread-local storage but none of
/// the other threads.  A solver that keeps per-thread state pointing at
/// helper threads (HiGHS 1.16 keeps one task scheduler per OS thread, its
/// workers being threads of the parent) would find that state on the
/// forking thread with every worker gone: resetting it joins threads that
/// do not exist in the child (SIGSEGV in `pthread_clockjoin_ex`), and
/// using it hands tasks to nobody.  A fresh thread starts with empty
/// thread-local storage, so the solver builds its state from scratch, as
/// in a new process.  Falls back to the calling thread when no thread can
/// be created (the probe then behaves as before).
[[nodiscard]] int run_probe_on_fresh_thread(solver_backend_factory_fn create_fn,
                                            const std::string& solver_name,
                                            std::string& what) noexcept
{
  int code = solver_probe::failed;
  std::thread worker;
  try {
    worker = std::thread {
        [&] { code = run_solver_probe(create_fn, solver_name, what); },
    };
  } catch (const std::system_error&) {
    return run_solver_probe(create_fn, solver_name, what);
  }
  try {
    worker.join();
  } catch (const std::system_error&) {
    // Cannot happen for a joinable thread of this process; never let the
    // destructor of a joinable std::thread terminate the probe child.
    ::_exit(solver_probe::failed);
  }
  return code;
}
#endif

/// Raw outcome of one probe attempt.
struct ProbeAttempt
{
  /// Probe exit code; `std::nullopt` when the child died by a signal or
  /// did not answer in time.
  std::optional<int> code;
  /// Human-readable reason (exit code / signal / timeout + message).
  std::string detail;
};

/// Describe probe exit code @p code with the child's message @p what.
[[nodiscard]] std::string describe_probe_code(int code, std::string_view what)
{
  return solver_probe::describe_code(code, what);
}

/// Whether a failed attempt is worth one more try (see
/// `solver_probe::code_retryable`).
[[nodiscard]] bool probe_retryable(const ProbeAttempt& a) noexcept
{
  return solver_probe::code_retryable(a.code);
}

#if GTOPT_PLATFORM_POSIX
/// Read what the probe child wrote to @p fd (non-blocking, bounded).
[[nodiscard]] std::string read_probe_message(int fd)
{
  std::string text;
  if (fd < 0) {
    return text;
  }
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  (void)::fcntl(fd, F_SETFL, O_NONBLOCK);
  std::array<char, 256> buf {};
  while (text.size() < probe_what_max) {
    const auto n = ::read(fd, buf.data(), buf.size());
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      break;
    }
    text.append(buf.data(), static_cast<std::size_t>(n));
  }
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
    text.pop_back();
  }
  return text;
}
#endif

/// Turn a probe outcome into the validation verdict and log why a solver
/// is dropped.  @p code is the probe exit code (`std::nullopt` when the
/// child died by a signal or timed out); @p detail describes it for the
/// log.  The error carries the reason for `load_errors()`.
[[nodiscard]] std::expected<void, std::string> accept_probe_outcome(
    std::optional<int> code,
    std::string_view detail,
    const std::string& solver_name,
    const std::string& plugin_name)
{
  if (code == probe_ok) {
    return {};
  }

  // License-gated backend: the plugin is healthy but the solver cannot
  // start without a license (e.g. gurobi with no gurobi.lic, mindopt
  // MDOstartenv rc=-10).  Removing it from the registry is the clean
  // gate — `available_solvers()` / `exact_mip_solvers()` never list it, so
  // every per-solver test sweep skips it instead of failing.
  if (code == probe_license) {
    SPDLOG_WARN(
        "Solver '{}' from plugin '{}' is unavailable: license not found or "
        "invalid — skipping it (install a valid license to enable it).",
        solver_name,
        plugin_name);
    return std::unexpected(std::string {detail});
  }

  // Solver that cannot run on this host (e.g. cuOpt with no NVIDIA GPU):
  // the plugin is healthy, the hardware / driver is missing.  Definitive,
  // like a missing license.
  if (code == probe_unavailable) {
    SPDLOG_WARN(
        "Solver '{}' from plugin '{}' is unavailable — skipping it ({}).",
        solver_name,
        plugin_name,
        detail);
    return std::unexpected(std::string {detail});
  }

  SPDLOG_WARN(
      "Solver '{}' from plugin '{}' failed validation ({}). "
      "Typical causes: an ABI mismatch between the solver library and "
      "the gtopt binary (e.g. mixed gcc/clang compilers), or a host out "
      "of threads / memory.",
      solver_name,
      plugin_name,
      detail);
  return std::unexpected(std::string {detail});
}

}  // namespace

int solver_probe::classify_exception(const std::exception& e) noexcept
{
  // Matched by TYPE: a plugin throws `SolverUnavailableError` on purpose,
  // no message wording is involved.
  if (dynamic_cast<const SolverUnavailableError*>(&e) != nullptr) {
    return unavailable;
  }
  const std::string_view msg {e.what()};
  return msg.contains("icense") ? license : failed;
}

std::string solver_probe::describe_code(int code, std::string_view what)
{
  std::string text;
  switch (code) {
    case ok:
      text = "ok";
      break;
    case not_optimal:
      text = "test LP not proven optimal (exit code 2)";
      break;
    case license:
      text = std::format("{} (exit code {})", k_solver_license_marker, license);
      break;
    case orphan:
      text = "probe parent vanished (exit code 4)";
      break;
    case unavailable:
      text = std::format(
          "{} (exit code {})", k_solver_unavailable_marker, unavailable);
      break;
    default:
      text = std::format("probe failed (exit code {})", code);
      break;
  }
  if (!what.empty()) {
    text += std::format(": {}", what);
  }
  return text;
}

bool solver_probe::code_retryable(std::optional<int> code) noexcept
{
  return code != ok && code != license && code != orphan && code != unavailable;
}

#if GTOPT_PLATFORM_POSIX
bool SolverRegistry::arm_child_parent_death_signal(pid_t parent_pid) noexcept
{
  // Die with the parent: if `gtopt --solvers` is killed (e.g. by a caller's
  // subprocess timeout) a hung validation child must not linger as an
  // orphan.  PDEATHSIG fires when the parent *thread* exits; the probe runs
  // on the main thread of a CLI process, which is what we want.
#  ifdef __linux__
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  (void)::prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
#  endif
  // (macOS has no PDEATHSIG: the child relies on this check and on the
  // parent's timeout kill.)  The parent may already be gone before the
  // prctl took effect: then we were reparented (to init or a subreaper)
  // and must exit ourselves.
  return ::getppid() == parent_pid;
}

std::optional<int> SolverRegistry::wait_child_with_timeout(
    pid_t pid, std::chrono::milliseconds timeout) noexcept
{
  using clock = std::chrono::steady_clock;
  const auto deadline = clock::now() + timeout;
  auto backoff = std::chrono::milliseconds {1};
  constexpr auto max_backoff = std::chrono::milliseconds {50};

  while (true) {
    int status = 0;
    const pid_t r = ::waitpid(pid, &status, WNOHANG);
    if (r == pid) {
      return status;
    }
    if (r == -1) {
      if (errno == EINTR) {
        continue;
      }
      // ECHILD etc.: nothing to wait for.  Matches the historic blocking
      // waitpid() whose ignored failure left status = 0.
      return 0;
    }
    // r == 0: child still running.
    if (clock::now() >= deadline) {
      break;
    }
    std::this_thread::sleep_for(backoff);
    backoff = std::min(backoff * 2, max_backoff);
  }

  // Timed out: kill and reap so no zombie / orphan survives.
  (void)::kill(pid, SIGKILL);
  int status = 0;
  while (::waitpid(pid, &status, 0) == -1 && errno == EINTR) {}
  return std::nullopt;
}
#endif

namespace
{

/// Install a synchronous default logger writing to @p sink, after
/// detaching the registry's inherited handles (see
/// `SolverRegistry::reset_default_logger_after_fork` for the order).
void install_child_default_logger(const spdlog::sink_ptr& sink) noexcept
{
  // Order matters: spdlog::drop_all() clears the registry AND resets the
  // default logger to null (registry::drop_all → default_logger_.reset()).
  // Detach the inherited async handles FIRST, then install the fresh
  // synchronous default so it survives.  Installing before dropping leaves a
  // null default logger, and the next spdlog::*() call dereferences it — the
  // validation child SIGSEGV'd exactly here (should_log() on null, si_addr
  // 0x40) on every run that validated an unavailable plugin (e.g. MindOpt).
  try {
    spdlog::drop_all();
    auto child_logger =
        std::make_shared<spdlog::logger>("gtopt_child_validator", sink);
    child_logger->set_level(spdlog::level::warn);
    spdlog::set_default_logger(std::move(child_logger));
  } catch (...) {
    // Best effort — if the logger swap fails, validation continues without
    // logging.  We must NOT propagate exceptions across the fork barrier.
  }
}

/// A fresh `Fd2Sink`, or null when it cannot be allocated.
[[nodiscard]] spdlog::sink_ptr make_fd2_sink() noexcept
{
  try {
    return std::make_shared<Fd2Sink>();
  } catch (...) {
    return nullptr;
  }
}

}  // namespace

void SolverRegistry::reset_default_logger_after_fork() noexcept
{
  // Fd2Sink, NOT stderr_color_sink_mt: the latter locks spdlog's static
  // console mutex, which a parent thread may have held at fork() time.
  if (const auto sink = make_fd2_sink()) {
    install_child_default_logger(sink);
  }
}

void SolverRegistry::isolate_logging_after_fork() noexcept
{
  // One Fd2Sink for EVERY logger the child can reach
  // (registry, retired defaults, the default itself), not only the new
  // default — a logger left on the parent's stderr_color_sink_mt blocks
  // forever on the console mutex a parent thread held at fork() time.
  if (const auto sink = make_fd2_sink()) {
    redirect_loggers_after_fork(sink);
    install_child_default_logger(sink);
  }
}

namespace
{

#if GTOPT_PLATFORM_POSIX
/// " (SIGSEGV)"-style label of the signals a probe child typically dies of.
[[nodiscard]] std::string_view signal_label(int sig) noexcept
{
  switch (sig) {
    case SIGSEGV:
      return " (SIGSEGV)";
    case SIGABRT:
      return " (SIGABRT)";
    case SIGBUS:
      return " (SIGBUS)";
    case SIGILL:
      return " (SIGILL)";
    case SIGFPE:
      return " (SIGFPE)";
    case SIGKILL:
      return " (SIGKILL, e.g. out of memory)";
    default:
      return "";
  }
}
#endif

/// One probe attempt in a fork child (see `validate_solver_subprocess`).
[[nodiscard]] ProbeAttempt probe_solver_once(
    solver_backend_factory_fn create_fn,
    const std::string& solver_name,
    std::chrono::milliseconds timeout)
{
  // ThreadSanitizer cannot follow a multi-threaded fork(): the child dies
  // ("starting new threads after multi-threaded fork is not supported",
  // exit 66) as soon as the probe's solver spawns a thread (HiGHS and
  // MindOpt always do), so every such solver would be dropped and
  // GTOPT_SOLVER would fall back to another backend.  A TSan build is a
  // development build against known-good solver libraries: run the same
  // probe in-process instead.
  // Windows has no fork(): the probe runs in-process there too (a solver
  // that crashes in the probe takes gtopt down with it, as in TSan
  // builds; docs/design/windows-port.md, section 3.1).
  if constexpr (k_tsan_build || platform::is_windows) {
    std::ignore = timeout;
    std::string what;
    const int code = run_solver_probe(create_fn, solver_name, what);
    return {
        .code = code,
        .detail = std::format("in-process probe: {}",
                              describe_probe_code(code, what)),
    };
  }

#if GTOPT_PLATFORM_POSIX
  // The child reports its exception message through this pipe (the exit
  // code alone cannot say *why* the probe failed).  Best effort: without
  // a pipe the probe still runs and only the message is lost.
  std::array<int, 2> fds {
      -1,
      -1,
  };
  if (platform::pipe_cloexec(fds) != 0) {
    fds = {
        -1,
        -1,
    };
  }
  const auto close_fd = [](int& fd) noexcept
  {
    if (fd >= 0) {
      (void)::close(fd);
      fd = -1;
    }
  };

  const pid_t parent_pid = ::getpid();
  // Fork a child process to test the solver backend.
  // This isolates the parent from SEGFAULTs caused by ABI mismatches
  // in the underlying solver library (e.g. COIN-OR compiled with GCC
  // but the plugin loaded into a Clang-compiled binary).
  const pid_t pid = ::fork();

  if (pid == -1) {
    close_fd(fds[0]);
    close_fd(fds[1]);
    // fork() failed — cannot validate, assume solver is usable.
    SPDLOG_WARN("fork() failed while validating solver '{}', assuming usable",
                solver_name);
    return {.code = probe_ok, .detail = "fork() failed, assumed usable"};
  }

  if (pid == 0) {
    // FIRST, before any code that may log: every logger
    // of the child onto a fresh fd-2 sink with a null_mutex.  Nothing
    // above this line logs; keep it that way.
    SolverRegistry::isolate_logging_after_fork();
    close_fd(fds[0]);
    // Die with the parent; bail out if it is already gone (orphan guard).
    if (!SolverRegistry::arm_child_parent_death_signal(parent_pid)) {
      ::_exit(probe_orphan);
    }

    // Child process: create a backend and exercise it end-to-end.
    // Any crash here (SIGSEGV, SIGABRT, etc.) terminates only the child.
    //
    // ── async-logger fork race ─────────────────────────────────────────
    // The parent installs `gtopt_async` as the default logger at the top
    // of `main()`.  `fork()` duplicates the parent's address space but
    // does NOT replicate threads — so the inherited `async_logger` here
    // has a queue + handle but no worker thread to drain it.  Any
    // `spdlog::*(...)` call from this branch would enqueue into a dead
    // queue (and, under the `block` policy, deadlock forever; under
    // `overrun_oldest`, silently lose every message including the
    // diagnostic that should help the user understand what went wrong).
    //
    // Mitigation: `isolate_logging_after_fork()`, the first call of this
    // branch, swapped in a fresh synchronous fd-2 logger and pointed
    // every other reachable logger at the same sink (see
    // SolverRegistry::reset_default_logger_after_fork for the ordering
    // rationale).  We deliberately don't call `spdlog::shutdown()` — that
    // walks the registry and flushes every async logger (including ours),
    // which would just hang.

    // Signal manager: the parent blocks SIGTERM / SIGINT / ... in every
    // thread and ignores SIGPIPE; the child must not inherit that (a
    // stuck probe must stay killable, a broken pipe must not be ignored).
    // Restore the default dispositions and unblock the mask before the
    // probe runs (also done by the pthread_atfork child handler; a no-op
    // without a manager).
    SignalManager::reset_in_child();

    // Reset signal handlers so doctest's crash-recovery logic (inherited
    // from the parent via fork) does not fire inside the child — without
    // this, an uncaught exception → abort → doctest's SIGABRT handler
    // → spurious crash output that confuses doctest's test-rerun loop.
    // SIG_DFL expands to a C-style cast and the ::signal result is
    // deliberately discarded (best-effort child-side reset).
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-cstyle-cast,cert-err33-c)
    ::signal(SIGABRT, SIG_DFL);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-cstyle-cast,cert-err33-c)
    ::signal(SIGSEGV, SIG_DFL);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-cstyle-cast,cert-err33-c)
    ::signal(SIGFPE, SIG_DFL);

    std::string what;
    const int code = run_probe_on_fresh_thread(create_fn, solver_name, what);
    if (!what.empty() && fds[1] >= 0) {
      // Best effort; the result is kept only to satisfy warn_unused_result.
      [[maybe_unused]] const auto written =
          ::write(fds[1], what.data(), what.size());
    }
    ::_exit(code);
  }

  close_fd(fds[1]);
  // Parent: wait for the child, bounded.  This timeout exists ONLY for this
  // administrative startup probe: a child that inherited a lock held at
  // fork() time would otherwise block `gtopt --solvers` forever.
  const auto waited = SolverRegistry::wait_child_with_timeout(pid, timeout);
  const auto what = read_probe_message(fds[0]);
  close_fd(fds[0]);
  if (!waited.has_value()) {
    const auto secs =
        std::chrono::duration_cast<std::chrono::seconds>(timeout).count();
    return {
        .code = std::nullopt,
        .detail = std::format(
            "validation timed out: no answer in {} (child pid {} "
            "killed){}",
            secs > 0 ? std::format("{} s", secs)
                     : std::format("{} ms", timeout.count()),
            pid,
            what.empty() ? std::string {} : std::format(": {}", what)),
    };
  }
  const int status = *waited;

  //  - POSIX macros use bitwise ops
  if (WIFSIGNALED(status)) {
    const int sig = WTERMSIG(status);
    return {
        .code = std::nullopt,
        .detail = std::format(
            "probe killed by signal {}{}{}",
            sig,
            signal_label(sig),
            what.empty() ? std::string {} : std::format(": {}", what)),
    };
  }
  const int code = WEXITSTATUS(status);
  return {.code = code, .detail = describe_probe_code(code, what)};
#endif
}

}  // namespace

std::expected<void, std::string> SolverRegistry::validate_solver_subprocess(
    const PluginHandle& plugin,
    const std::string& solver_name,
    std::chrono::milliseconds timeout)
{
  // A probe that fails for a possibly transient reason (crash, a thread
  // that could not be created on a loaded host, a lock inherited across
  // fork(), no answer in time) is retried ONCE with a fresh child before
  // the solver is dropped — never by shrinking the timeout.  A broken
  // plugin fails both attempts; only the first failure costs extra.
  auto attempt = probe_solver_once(plugin.create_fn, solver_name, timeout);
  if (probe_retryable(attempt)) {
    SPDLOG_WARN(
        "Validation of solver '{}' (plugin '{}') failed ({}); retrying once",
        solver_name,
        plugin.plugin_name,
        attempt.detail);
    auto first = std::move(attempt);
    attempt = probe_solver_once(plugin.create_fn, solver_name, timeout);
    if (attempt.code == probe_ok) {
      SPDLOG_WARN(
          "Validation of solver '{}' (plugin '{}') passed on the retry "
          "(first attempt: {})",
          solver_name,
          plugin.plugin_name,
          first.detail);
    } else {
      attempt.detail =
          std::format("{}; retry: {}", first.detail, attempt.detail);
    }
  }
  return accept_probe_outcome(
      attempt.code, attempt.detail, solver_name, plugin.plugin_name);
}

std::expected<void, std::string> SolverRegistry::validate_solver(
    std::string_view solver_name)
{
  solver_backend_factory_fn create_fn {};
  std::string plugin_name;
  {
    const std::scoped_lock lock(m_mutex_);
    for (const auto& plugin : m_plugins_) {
      if (std::ranges::contains(plugin.solver_names, solver_name)) {
        create_fn = plugin.create_fn;
        plugin_name = plugin.plugin_name;
        break;
      }
    }
  }
  if (create_fn == nullptr) {
    return std::unexpected(
        std::format("solver '{}' is not loaded", solver_name));
  }
  PluginHandle probe;
  probe.create_fn = create_fn;
  probe.plugin_name = std::move(plugin_name);
  return validate_solver_subprocess(
      probe, std::string {solver_name}, solver_probe_timeout_from_env());
}

std::size_t SolverRegistry::validation_probe_count(
    std::string_view solver_name) const
{
  const std::scoped_lock lock(m_mutex_);
  const auto it = std::ranges::find(m_probe_counts_,
                                    solver_name,
                                    [](const auto& e) -> std::string_view
                                    { return e.first; });
  return it == m_probe_counts_.end() ? 0 : it->second;
}

bool SolverRegistry::drop_unvalidated_solver(const PluginHandle& plugin,
                                             const std::string& name)
{
  if (const auto it = std::ranges::find(m_probe_counts_,
                                        name,
                                        [](const auto& e) -> const std::string&
                                        { return e.first; });
      it != m_probe_counts_.end())
  {
    ++it->second;
  } else {
    m_probe_counts_.emplace_back(name, 1);
  }
  const auto verdict =
      validate_solver_subprocess(plugin, name, solver_probe_timeout_from_env());
  if (verdict.has_value()) {
    return false;
  }
  m_load_errors_.push_back(
      std::format("Solver '{}' removed: failed subprocess validation ({})",
                  name,
                  verdict.error()));
  return true;
}

void SolverRegistry::validate_loaded_solvers()
{
  for (auto& plugin : m_plugins_) {
    // Probed already (e.g. by `ensure_solver_loaded` before this
    // `load_all_plugins`): never re-probe; see PluginHandle::validated.
    if (plugin.validated) {
      continue;
    }
    std::erase_if(plugin.solver_names,
                  [this, &plugin](const std::string& name)
                  { return drop_unvalidated_solver(plugin, name); });
    plugin.validated = true;
  }

  // Remove plugins with no remaining solver names.
  std::erase_if(m_plugins_,
                [](const PluginHandle& p) { return p.solver_names.empty(); });
}

void SolverRegistry::load_plugins_unprobed(
    std::span<const std::string_view> plugin_names)
{
  const std::scoped_lock lock(m_mutex_);
  const auto first_new = m_load_errors_.size();
  for (const auto name : plugin_names) {
    const auto target =
        std::format("libgtopt_solver_{}{}", name, platform::plugin_suffix);
    for (auto it = m_pending_paths_.begin(); it != m_pending_paths_.end();) {
      if (it->filename() != target) {
        ++it;
        continue;
      }
      const auto path = std::move(*it);
      it = m_pending_paths_.erase(it);
      if (load_plugin(path)) {
        // No probe: `validated` stays false; the first use probes it.
        m_plugins_.back().probe_deferred = true;
      }
    }
  }
  note_strict_failures(first_new);
}

bool SolverRegistry::forget_pending_plugin(const std::filesystem::path& path)
{
  const std::scoped_lock lock(m_mutex_);
  return std::erase(m_pending_paths_, path) > 0;
}

void SolverRegistry::load_all_plugins()
{
  const std::scoped_lock lock(m_mutex_);
  if (m_all_loaded_) {
    return;
  }
  const auto first_new = m_load_errors_.size();
  for (const auto& path : m_pending_paths_) {
    load_plugin(path);
  }
  m_pending_paths_.clear();
  validate_loaded_solvers();
  m_all_loaded_ = true;
  note_strict_failures(first_new);
}

void SolverRegistry::note_strict_failures(std::size_t first_new)
{
  if (first_new >= m_load_errors_.size()
      || plugin_trust_mode_from_env() != PluginTrustMode::strict)
  {
    return;
  }
  m_strict_failures_.insert(
      m_strict_failures_.end(),
      m_load_errors_.begin() + static_cast<std::ptrdiff_t>(first_new),
      m_load_errors_.end());
}

std::string SolverRegistry::strict_trust_failure() const
{
  const std::scoped_lock lock(m_mutex_);
  return strict_trust_error(m_strict_failures_);
}

void SolverRegistry::throw_if_strict_failed_unlocked() const
{
  if (!m_strict_failures_.empty()) {
    throw std::runtime_error(strict_trust_error(m_strict_failures_));
  }
}

bool SolverRegistry::ensure_solver_loaded(std::string_view solver_name,
                                          bool filename_only)
{
  const std::scoped_lock lock(m_mutex_);
  const auto first_new = m_load_errors_.size();
  const bool loaded = ensure_solver_loaded_impl(solver_name, filename_only);
  note_strict_failures(first_new);
  return loaded;
}

bool SolverRegistry::ensure_solver_loaded_impl(std::string_view solver_name,
                                               bool filename_only)
{
  // Already loaded?  A plugin loaded without the probe
  // (`load_plugins_unprobed`) is probed now, before its first use.  Only
  // those (`probe_deferred`): a built-in backend or a plugin registered
  // by any other path keeps its historic behaviour (probed only by
  // `load_all_plugins`).
  if (has_solver_unlocked(solver_name)) {
    for (auto& plugin : m_plugins_) {
      if (plugin.probe_deferred && !plugin.validated
          && std::ranges::contains(plugin.solver_names, solver_name))
      {
        std::erase_if(plugin.solver_names,
                      [this, &plugin](const std::string& name)
                      { return drop_unvalidated_solver(plugin, name); });
        plugin.validated = true;
        plugin.probe_deferred = false;
      }
    }
    std::erase_if(m_plugins_,
                  [](const PluginHandle& p) { return p.solver_names.empty(); });
    return has_solver_unlocked(solver_name);
  }

  // Try loading pending plugins one by one until we find the solver.
  // We infer the solver name from the plugin filename to try the most
  // likely candidate first (e.g., "highs" → libgtopt_solver_highs.so).
  const auto target =
      std::format("libgtopt_solver_{}{}", solver_name, platform::plugin_suffix);

  // First pass: try the best-match filename.
  for (auto it = m_pending_paths_.begin(); it != m_pending_paths_.end();) {
    if (it->filename() != target) {
      ++it;
      continue;
    }
    const auto path = std::move(*it);
    it = m_pending_paths_.erase(it);
    load_plugin(path);
    // Validate only the newly loaded plugin.
    if (!m_plugins_.empty()) {
      auto& last = m_plugins_.back();
      std::erase_if(last.solver_names,
                    [this, &last](const std::string& name)
                    { return drop_unvalidated_solver(last, name); });
      last.validated = true;
      if (last.solver_names.empty()) {
        m_plugins_.pop_back();
      }
    }
    if (has_solver_unlocked(solver_name)) {
      return true;
    }
    // Validation failed and removed the solver: keep scanning the
    // remaining candidates.  `it` already points past the erased entry —
    // incrementing the erased iterator here was UB (SIGSEGV in
    // path::filename) whenever the requested solver failed validation.
  }

  // Second pass: try all remaining pending plugins.
  // Skip if caller only wants filename-based matching (e.g. default_solver
  // probing — avoids loading every plugin when a name isn't found).
  if (filename_only) {
    return false;
  }
  while (!m_pending_paths_.empty()) {
    const auto path = m_pending_paths_.back();
    m_pending_paths_.pop_back();
    load_plugin(path);
    // Validate the newly loaded plugin.
    if (!m_plugins_.empty()) {
      auto& last = m_plugins_.back();
      std::erase_if(last.solver_names,
                    [this, &last](const std::string& name)
                    { return drop_unvalidated_solver(last, name); });
      last.validated = true;
      if (last.solver_names.empty()) {
        m_plugins_.pop_back();
      }
    }
    if (has_solver_unlocked(solver_name)) {
      return true;
    }
  }

  return false;
}

std::unique_ptr<SolverBackend> SolverRegistry::create(
    std::string_view solver_name)
{
  // We must NOT hold `m_mutex_` across `plugin.create_fn()`: for
  // heavyweight backends (notably CPLEX → `CPXopenCPLEX()`) that call
  // can take several milliseconds per invocation, and the
  // `PlanningLP::create_systems` parallel build fires one
  // `LinearInterface(...)` per (scene, phase) cell (`linear_interface.
  // cpp:75-80`).  With hundreds of cells and a non-trivial per-create
  // cost, the old hold-lock-across-create_fn pattern serialized the
  // whole build onto a single mutex and capped pool efficiency.
  //
  // Lookup runs under the lock — `m_plugins_` is a vector and would
  // be UB to read unlocked if a concurrent `ensure_solver_loaded`
  // could grow it — but we copy the function pointer and plugin name
  // out of the lookup, release the lock, and *then* call `create_fn`.
  // Each plugin is a DSO whose text segment is stable once loaded, so
  // concurrent calls into `create_fn` are safe by construction.
  solver_backend_factory_fn create_fn {};
  std::string plugin_name;
  {
    const std::scoped_lock lock(m_mutex_);
    ensure_solver_loaded(solver_name);
    // --plugin-trust strict: a failed plugin check stops the run.
    throw_if_strict_failed_unlocked();
    for (const auto& plugin : m_plugins_) {
      for (const auto& name : plugin.solver_names) {
        if (name == solver_name) {
          create_fn = plugin.create_fn;
          plugin_name = plugin.plugin_name;
          break;
        }
      }
      if (create_fn != nullptr) {
        break;
      }
    }
  }  // ← lock released here, before the heavy create_fn call.

  if (create_fn != nullptr) {
    auto* backend = create_fn(std::string(solver_name).c_str());
    // cppcheck-suppress danglingTemporaryLifetime ; arg not retained
    if (backend == nullptr) {
      throw std::runtime_error(
          std::format("Plugin '{}' failed to create solver '{}'",
                      plugin_name,
                      solver_name));
    }
    // cppcheck-suppress returnDanglingLifetime ; owns the heap backend
    return std::unique_ptr<SolverBackend>(backend);
  }

  // Unknown solver — load everything so the error message can list
  // every available alternative.  Re-acquires the lock inside
  // `load_all_plugins` / `available_solvers`.
  load_all_plugins();
  const auto available = available_solvers();
  std::vector<std::string> errors;
  {
    const std::scoped_lock lock(m_mutex_);
    throw_if_strict_failed_unlocked();
    errors = m_load_errors_;
  }
  throw std::runtime_error(
      solver_unavailable_message(solver_name, available, errors));
}

std::vector<std::string> solver_load_errors(
    std::string_view solver_name, const std::vector<std::string>& load_errors)
{
  const auto by_solver = std::format("Solver '{}'", solver_name);
  const auto by_plugin = std::format("libgtopt_solver_{}", solver_name);
  std::vector<std::string> out;
  std::ranges::copy_if(
      load_errors,
      std::back_inserter(out),
      [&](const std::string& e)
      { return e.contains(by_solver) || e.contains(by_plugin); });
  return out;
}

bool env_solver_must_fail(std::string_view solver_name,
                          const std::vector<std::string>& load_errors,
                          bool fallback_on_refused)
{
  if (fallback_on_refused) {
    return false;
  }
  return std::ranges::any_of(solver_load_errors(solver_name, load_errors),
                             [](const std::string& e)
                             {
                               return e.contains(k_plugin_refused_marker)
                                   || e.contains(k_solver_unavailable_marker)
                                   || e.contains(k_solver_license_marker);
                             });
}

bool solver_fallback_on_refused_from_env()
{
  return env_flag_on(
      std::getenv(std::string(k_solver_fallback_on_refused_env).c_str()),
      k_solver_fallback_on_refused_env);
}

std::optional<std::chrono::milliseconds> parse_solver_probe_timeout(
    std::string_view text) noexcept
{
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
    text.remove_suffix(1);
  }
  if (text.empty()) {
    return std::nullopt;
  }
  double seconds = 0.0;
  const auto* const first = text.data();
  // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
  const auto* const last = first + text.size();
  const auto [ptr, ec] = std::from_chars(first, last, seconds);
  if (ec != std::errc {} || ptr != last || !std::isfinite(seconds)
      || seconds <= 0.0)
  {
    return std::nullopt;
  }
  constexpr double ms_per_s = 1000.0;
  const auto max_ms =
      static_cast<double>(SolverRegistry::max_validation_timeout.count());
  const double ms = std::min(std::ceil(seconds * ms_per_s), max_ms);
  return std::chrono::milliseconds {static_cast<std::int64_t>(ms)};
}

std::chrono::milliseconds solver_probe_timeout_from_env()
{
  const char* const value =
      std::getenv(std::string(k_solver_probe_timeout_env).c_str());
  if (value == nullptr) {
    return SolverRegistry::default_validation_timeout;
  }
  if (const auto timeout = parse_solver_probe_timeout(value)) {
    return *timeout;
  }
  static std::atomic<bool> warned {false};
  if (!warned.exchange(true)) {
    SPDLOG_WARN("{}='{}' is not a positive number of seconds; using {} s",
                k_solver_probe_timeout_env,
                value,
                std::chrono::duration_cast<std::chrono::seconds>(
                    SolverRegistry::default_validation_timeout)
                    .count());
  }
  return SolverRegistry::default_validation_timeout;
}

std::string solver_unavailable_message(
    std::string_view solver_name,
    const std::vector<std::string>& available,
    const std::vector<std::string>& load_errors)
{
  std::string out = std::format("Solver '{}' not available.", solver_name);
  const auto why = solver_load_errors(solver_name, load_errors);
  for (const auto& e : why) {
    out += std::format("\n  {}", e);
  }
  out +=
      std::format("{}Available solvers: {}",
                  why.empty() ? " " : "\n",
                  available.empty() ? std::string("(none — no plugins loaded)")
                                    : join_strings(available, ", "));
  return out;
}

std::string no_solver_message(const std::vector<std::string>& load_errors)
{
  const bool any_refused = std::ranges::any_of(
      load_errors,
      [](const std::string& e) { return e.contains(k_plugin_refused_marker); });
  if (!any_refused) {
    return "No solver plugins found.\n"
           "Hints:\n"
           "  - Set GTOPT_PLUGIN_DIR to the directory containing solver "
           "plugin libraries (outside this gtopt's install or build tree "
           "it also needs --allow-external-plugins)\n"
           "  - Ensure libgtopt_solver_osi.so and/or libgtopt_solver_highs.so "
           "are installed\n"
           "  - Install COIN-OR (coinor-libcbc-dev) for CLP/CBC support\n"
           "  - Install HiGHS for HiGHS support\n"
           "  - Run 'gtopt --solvers' to list available LP solvers";
  }
  std::string out =
      "No solver available: solver plugins were found, but every one was "
      "refused or failed to load:";
  for (const auto& e : load_errors) {
    out += std::format("\n  {}", e);
  }
  out +=
      "\nHints:\n"
      "  - Each refusal above names its fix and its override\n"
      "  - --plugin-check=warning (or GTOPT_PLUGIN_CHECK=warning) loads "
      "refused plugins anyway\n"
      "  - Run 'gtopt --solvers' to list the refused plugins";
  return out;
}

std::vector<std::string> SolverRegistry::available_solvers() const
{
  const std::scoped_lock lock(m_mutex_);
  // Use the `std::ranges::to(range)` call form, NOT the `range |
  // std::ranges::to<...>()` pipe form: clang-21 with libstdc++-14 (the coverage
  // build) fails to compile `views::join | std::ranges::to<...>()`
  // ("function 'forward_like<...>' with deduced return type cannot be used
  // before it is defined").  The call form — already used throughout
  // flat_helper.hpp and simulation_lp.cpp — compiles on every toolchain.
  return std::ranges::to<std::vector>(
      m_plugins_
      | std::views::transform([](const auto& p) -> const auto&
                              { return p.solver_names; })
      | std::views::join);
}

std::string_view SolverRegistry::default_solver()
{
  const std::scoped_lock lock(m_mutex_);

  // GTOPT_SOLVER env var overrides the default priority.  An exported but
  // EMPTY value means unset: ensure_solver_loaded("") would otherwise scan
  // and probe every plugin (~2.6 s per process instead of ~0.16 s).
  if (const auto* env = std::getenv("GTOPT_SOLVER");
      env != nullptr && *env != '\0')
  {
    const bool loaded = ensure_solver_loaded(env);
    // --plugin-trust strict: a failed plugin check stops the run (no
    // fallback, $GTOPT_SOLVER_FALLBACK_ON_REFUSED ignored).
    throw_if_strict_failed_unlocked();
    if (loaded) {
      return env;
    }
    // A REFUSED plugin (integrity / version / pin check), a solver that
    // cannot run on this host (no GPU) or has no license is an error, like
    // an explicit --solver; only a solver with no plugin falls back.
    // $GTOPT_SOLVER_FALLBACK_ON_REFUSED=1 restores "always fall back".
    if (env_solver_must_fail(
            env, m_load_errors_, solver_fallback_on_refused_from_env()))
    {
      load_all_plugins();
      throw std::runtime_error(
          solver_unavailable_message(env, available_solvers(), m_load_errors_));
    }
    const auto why = solver_load_errors(env, m_load_errors_);
    SPDLOG_WARN("GTOPT_SOLVER='{}' not available, falling back to auto{}{}",
                env,
                why.empty() ? "" : ": ",
                join_strings(why, "; "));
  }

  // Priority order: cplex > highs > mindopt > cbc > clp
  // First pass: try filename-based matching only (fast, no exhaustive scan).
  static constexpr std::array preferred = {
      "cplex",
      "highs",
      "mindopt",
      "cbc",
      "clp",
  };
  for (const auto* name : preferred) {
    const bool loaded = ensure_solver_loaded(name, /*filename_only=*/true);
    throw_if_strict_failed_unlocked();
    if (loaded) {
      return name;
    }
  }

  // Second pass: some solvers live in differently-named plugins
  // (e.g. "clp" in libgtopt_solver_osi.so).  Load all and pick best.
  load_all_plugins();
  throw_if_strict_failed_unlocked();
  for (const auto* name : preferred) {
    if (has_solver_unlocked(name)) {
      return name;
    }
  }

  throw std::runtime_error(no_solver_message(m_load_errors_));
}

bool SolverRegistry::has_solver_unlocked(std::string_view name) const
{
  return std::ranges::any_of(m_plugins_,
                             [name](const PluginHandle& plugin)
                             {
                               return std::ranges::any_of(
                                   plugin.solver_names,
                                   [name](const std::string& s)
                                   { return s == name; });
                             });
}

bool SolverRegistry::has_solver(std::string_view name) const
{
  const std::scoped_lock lock(m_mutex_);
  return has_solver_unlocked(name);
}

bool SolverRegistry::supports_mip(std::string_view name)
{
  // Use the public create() path so that lazy-load semantics match
  // the call-site that would actually instantiate the backend.
  try {
    auto backend = create(name);
    return backend && backend->supports_mip();
  } catch (const std::exception&) {
    return false;
  }
}

bool SolverRegistry::supports_sos2(std::string_view name)
{
  const std::string key {name.empty() ? default_solver() : name};
  {
    const std::scoped_lock lock(m_mutex_);
    for (const auto& [n, ok] : m_sos2_cache_) {
      if (n == key) {
        return ok;
      }
    }
  }
  // Probe outside the lock (create() may be slow, see create()).
  bool ok = false;
  try {
    auto backend = create(key);
    ok = backend && backend->supports_sos2();
  } catch (const std::exception&) {
    ok = false;
  }
  const std::scoped_lock lock(m_mutex_);
  if (std::ranges::none_of(m_sos2_cache_,
                           [&](const auto& e) { return e.first == key; }))
  {
    m_sos2_cache_.emplace_back(key, ok);
  }
  return ok;
}

bool SolverRegistry::has_mip_solver()
{
  load_all_plugins();
  const auto solvers = available_solvers();
  return std::ranges::any_of(
      solvers, [this](const std::string& s) { return supports_mip(s); });
}

void SolverRegistry::shutdown_plugins() noexcept
{
  try {
    const std::scoped_lock lock(m_mutex_);
    for (const auto& plugin : m_plugins_) {
      if (plugin.shutdown_fn != nullptr) {
        plugin.shutdown_fn();
      }
    }
  } catch (...) {  // NOLINT(bugprone-empty-catch): best effort at exit
  }
}

std::vector<PluginReport> SolverRegistry::plugin_reports() const
{
  const std::scoped_lock lock(m_mutex_);
  std::vector<PluginReport> out;
  out.reserve(m_plugins_.size());
  for (const auto& plugin : m_plugins_) {
    auto rep = plugin.report;
    std::erase_if(
        rep.solvers,
        [&plugin](const SolverLibraryReport& s)
        { return !std::ranges::contains(plugin.solver_names, s.solver); });
    out.push_back(std::move(rep));
  }
  return out;
}

const std::vector<std::string>& SolverRegistry::searched_directories() const
{
  return m_searched_dirs_;
}

const std::vector<std::string>& SolverRegistry::load_errors() const
{
  return m_load_errors_;
}

}  // namespace gtopt
