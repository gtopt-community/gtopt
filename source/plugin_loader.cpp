/**
 * @file      plugin_loader.cpp
 * @brief     The shared plugin loading steps (see plugin_loader.hpp)
 * @date      2026-12-07
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The integrity policy and `insecure_plugin_location` moved here from
 * solver_registry.cpp (unchanged); the open / dlsym / build-id / build-tag
 * steps are the code that was repeated in solver_registry.cpp,
 * nlp_registry.cpp and sparse_lu.cpp.
 */

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <string>
#include <system_error>

#include <gtopt/build_info.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/platform/dynlib.hpp>
#include <gtopt/platform/file_security.hpp>
#include <gtopt/platform/posix_io.hpp>
#include <gtopt/plugin_loader.hpp>
#include <gtopt/process_util.hpp>
#include <gtopt/sealed_loader.hpp>
#include <gtopt/sealed_mode.hpp>

#if GTOPT_PLATFORM_POSIX
#  include <sys/stat.h>
#  include <unistd.h>
#endif
#ifdef __linux__
#  include <fcntl.h>
#  include <unistd.h>
#endif

namespace gtopt
{

namespace
{
/// CLI override of the plugin check mode (`--plugin-check`); 0 = unset,
/// otherwise `PluginCheckMode` + 1.
std::atomic<int>& plugin_check_override() noexcept
{
  static std::atomic<int> value {0};
  return value;
}
}  // namespace

void set_plugin_check_mode(std::optional<PluginCheckMode> mode) noexcept
{
  plugin_check_override().store(mode.has_value() ? static_cast<int>(*mode) + 1
                                                 : 0);
}

std::pair<PluginCheckMode, PluginCheckSource> effective_plugin_check()
{
  // Precedence: --plugin-trust strict (forces error) > --plugin-check >
  // $GTOPT_PLUGIN_CHECK > compiled default.
  if (plugin_trust_mode_from_env() == PluginTrustMode::strict) {
    return {PluginCheckMode::error, PluginCheckSource::plugin_trust_strict};
  }
  const int v = plugin_check_override().load();
  if (v != 0) {
    return {static_cast<PluginCheckMode>(v - 1),
            PluginCheckSource::command_line};
  }
  if (const auto env = plugin_check_mode_from_env()) {
    return {*env, PluginCheckSource::environment};
  }
  return {k_default_plugin_check_mode, PluginCheckSource::compiled_default};
}

PluginIntegrityPolicy plugin_check_policy()
{
  const auto [mode, source] = effective_plugin_check();
  return {
      .mode = mode,
      .strict = source == PluginCheckSource::plugin_trust_strict,
  };
}

std::string_view insecure_plugin_location(const std::filesystem::path& path)
{
  // A missing / unreadable file is not refused here: dlopen reports it.
  if (platform::others_can_write(path)) {
    return "the file is world-writable";
  }
  if (is_world_writable_directory(path.parent_path())) {
    return "its directory is world-writable";
  }
  return {};
}

std::string_view to_string(PluginLoadStage s) noexcept
{
  switch (s) {
    case PluginLoadStage::sealed_listing:
      return "sealed_listing";
    case PluginLoadStage::insecure_location:
      return "insecure_location";
    case PluginLoadStage::build_id:
      return "build_id";
    case PluginLoadStage::open:
      return "open";
    case PluginLoadStage::missing_symbol:
      return "missing_symbol";
    case PluginLoadStage::abi_mismatch:
      return "abi_mismatch";
    case PluginLoadStage::build_tag:
      return "build_tag";
    case PluginLoadStage::trust:
      return "trust";
  }
  return "?";
}

std::string default_plugin_refusal(std::string_view label,
                                   PluginLoadStage stage,
                                   const std::filesystem::path& path,
                                   std::string_view detail)
{
  switch (stage) {
    case PluginLoadStage::insecure_location:
    case PluginLoadStage::trust:
    case PluginLoadStage::abi_mismatch:
      return std::format("{} {} {}: {}",
                         label,
                         path.string(),
                         k_plugin_refused_marker,
                         detail);
    case PluginLoadStage::missing_symbol:
      return std::format(
          "{} {}: missing entry point {}", label, path.string(), detail);
    default:
      return std::format("{} {}: {}", label, path.string(), detail);
  }
}

std::string sealed_refusal(std::string_view label,
                           const std::filesystem::path& path,
                           std::string_view why)
{
  return sealed::load_refusal(label, path, why);
}

namespace plugin_load
{

std::vector<std::filesystem::path> discover(
    const std::filesystem::path& dir,
    std::string_view prefix,
    std::string_view suffix,
    std::span<const std::filesystem::path> known,
    std::vector<std::string>* searched)
{
  std::vector<std::filesystem::path> out;
  std::error_code ec;
  const auto canonical_dir = std::filesystem::weakly_canonical(dir, ec);
  const auto& search_dir = ec ? dir : canonical_dir;
  if (searched != nullptr) {
    searched->push_back(search_dir.string());
  }
  if (!std::filesystem::is_directory(search_dir, ec)) {
    return out;
  }
  for (const auto& entry : std::filesystem::directory_iterator(search_dir, ec))
  {
    if (!entry.is_regular_file()) {
      continue;
    }
    const auto filename = entry.path().filename().string();
    if (!filename.starts_with(prefix) || !filename.ends_with(suffix)) {
      continue;
    }
    const auto canon = std::filesystem::weakly_canonical(entry.path(), ec);
    const auto& path = ec ? entry.path() : canon;
    const auto same = [&](const auto& p) { return p == path; };
    if (std::ranges::none_of(known, same) && std::ranges::none_of(out, same)) {
      out.push_back(path);
    }
  }
  return out;
}

std::string sealed_listing_problem(const std::filesystem::path& path)
{
  if (!sealed::active()) {
    return {};
  }
  return sealed::running_listing_problem(path);
}

std::string trust_problem(const std::filesystem::path& path)
{
  if (plugin_trust_mode_from_env() == PluginTrustMode::strict) {
#if GTOPT_PLATFORM_POSIX
    const auto euid = static_cast<unsigned>(::geteuid());
#else
    const unsigned euid = 0;  // Windows: owner / DACL rule instead
#endif
    if (auto why = plugin_ownership_problem(path, euid); !why.empty()) {
      return std::format("plugin trust 'strict': {}", why);
    }
  }
  if (const auto* allow = plugin_allowlist_from_env(); allow != nullptr) {
    if (!allow->has_value()) {
      return allow->error();
    }
    const auto d = check_plugin_allowlist(path, sha256_file(path), **allow);
    if (d.verdict == IntegrityVerdict::refuse) {
      return d.message;
    }
  }
  if (const auto hook = plugin_admission_hook(); hook != nullptr) {
    if (auto admitted = hook(path); !admitted) {
      return std::move(admitted.error());
    }
  }
  return {};
}

std::string origin_dependency_problem(const std::filesystem::path& dep)
{
  if (const auto why = insecure_plugin_location(dep); !why.empty()) {
    return std::string {why};
  }
  if (plugin_trust_mode_from_env() == PluginTrustMode::strict) {
#if GTOPT_PLATFORM_POSIX
    const auto euid = static_cast<unsigned>(::geteuid());
#else
    const unsigned euid = 0;  // Windows: owner / DACL rule instead
#endif
    if (auto why = plugin_ownership_problem(dep, euid); !why.empty()) {
      return std::format("plugin trust 'strict': {}", why);
    }
  }
  return {};
}

VendorLibraryTrust running_vendor_library_trust()
{
#if GTOPT_PLATFORM_POSIX
  const auto euid = static_cast<unsigned>(::geteuid());
#else
  const unsigned euid = 0;  // Windows: owner / DACL rule instead
#endif
  VendorLibraryTrust trust {
      .strict = plugin_trust_mode_from_env() == PluginTrustMode::strict,
      .sealed = sealed::active(),
      .trusted = nullptr,
      .euid = euid,
  };
  if (trust.sealed) {
    if (const auto& files = sealed::running_trusted_files(); files) {
      trust.trusted = &*files;
    }
  }
  return trust;
}

std::expected<std::filesystem::path, std::string> vendor_library_dir(
    std::string_view env_name,
    std::string_view env_value,
    const std::filesystem::path& sdk_dir,
    std::string_view file_name,
    const VendorLibraryTrust& trust)
{
  if (!trust.strict && !trust.sealed) {
    return env_value.empty() ? sdk_dir : std::filesystem::path {env_value};
  }
  const std::string_view mode =
      trust.sealed ? "sealed gtopt" : "plugin trust 'strict'";
  if (sdk_dir.empty()) {
    return std::unexpected(std::format(
        "{}: the directory of the vendor library the plugin loaded is "
        "unknown, so ${} cannot be checked ({} not loaded)",
        mode,
        env_name,
        file_name));
  }
  std::error_code ec;
  auto trusted_dir = std::filesystem::weakly_canonical(sdk_dir, ec);
  if (ec) {
    trusted_dir = sdk_dir.lexically_normal();
  }
  if (!env_value.empty()) {
    const std::filesystem::path env_dir {env_value};
    auto dir = std::filesystem::weakly_canonical(env_dir, ec);
    if (ec) {
      dir = env_dir.lexically_normal();
    }
    if (dir != trusted_dir) {
      return std::unexpected(std::format(
          "{}: ${}={} is outside the trusted location {} (the directory "
          "of the vendor library the plugin loaded); {} is not loaded from "
          "there -- unset ${} or point it at {}",
          mode,
          env_name,
          env_value,
          trusted_dir.string(),
          file_name,
          env_name,
          trusted_dir.string()));
    }
  }
  const auto lib = trusted_dir / file_name;
  if (!std::filesystem::exists(lib, ec)) {
    return trusted_dir;  // nothing the SDK could load from there
  }
  if (trust.sealed) {
    if (trust.trusted == nullptr) {
      return std::unexpected(
          std::format("{}: {} (${}) is not loaded: no trusted install manifest",
                      mode,
                      lib.string(),
                      env_name));
    }
    if (auto why = sealed::listing_problem(lib, *trust.trusted, trust.euid);
        !why.empty())
    {
      return std::unexpected(
          std::format("{}: {} (${}): {}", mode, lib.string(), env_name, why));
    }
  }
  if (trust.strict) {
    if (auto why = plugin_ownership_problem(lib, trust.euid); !why.empty()) {
      return std::unexpected(
          std::format("{}: {} (${}): {}", mode, lib.string(), env_name, why));
    }
  }
  return trusted_dir;
}

BuildIdCheck check_build_id(const std::filesystem::path& path,
                            const PluginIntegrityPolicy& policy)
{
  BuildIdCheck out;
  // ELF build-id, or the LC_UUID of a Mach-O plugin (macOS).
  auto own_id = read_file_build_id(path);
  if (!own_id) {
    out.elf_error = std::move(own_id.error());
    return out;
  }
  out.elf_read = true;
  out.build_id = std::move(*own_id);
  const auto manifest = read_build_id_manifest(path);
  out.decision = check_plugin_build_id(
      path.string(),
      manifest ? std::optional<std::string_view> {*manifest} : std::nullopt,
      out.build_id.empty() ? std::nullopt
                           : std::optional<std::string_view> {out.build_id},
      policy);
  return out;
}

PluginFileSnapshot snapshot_plugin_file(const std::filesystem::path& path)
{
#if GTOPT_PLATFORM_POSIX
  // stat (not lstat): a symlinked plugin file resolves to its target,
  // which is the inode the open below pins.
  struct ::stat st {};
  if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
    return {};
  }
  return PluginFileSnapshot {
      .dev = static_cast<std::uint64_t>(st.st_dev),
      .ino = static_cast<std::uint64_t>(st.st_ino),
      .valid = true,
  };
#else
  return {};  // Windows: no snapshot (LoadLibraryExW by path)
#endif
}

std::expected<void*, OpenError> open(const std::filesystem::path& path,
                                     const PluginFileSnapshot& before)
{
  if (sealed::active()) {
    // Verified against the signed install manifest, loaded from the
    // verified descriptor (include/gtopt/sealed_loader.hpp) — the
    // race-free pattern this function ports to the standard loader.
    auto verified = sealed::dlopen_running(path, platform::dynlib_now_local);
    if (!verified) {
      return std::unexpected(OpenError {
          .sealed = true,
          .detail = std::move(verified.error()),
      });
    }
    return *verified;
  }
#ifdef __linux__
  // Race-free open (audit 2026-12, P1 — the verify→dlopen TOCTOU): every
  // pre-load check read the file by PATH; a swap between the last check
  // and this dlopen loaded the attacker's code.  Open the file ourselves,
  // confirm the descriptor is the inode the checks saw, and dlopen the
  // PINNED descriptor (/proc/<pid>/fd/<n>): a swap after this open cannot
  // change what is mapped.
  std::string resolved;
  constexpr platform::open_flags plugin_open_flags =
      platform::o_rdonly | platform::o_cloexec | platform::o_nofollow;
  int fd = platform::open_fd(path, plugin_open_flags);
  if (fd < 0 && errno == ELOOP) {
    // The plugin file itself is a symlink (an install layout may ship
    // libgtopt_solver_x.so -> versioned name): resolve it once and open
    // the target — the inode check against the snapshot below still
    // guards a swap (snapshot_plugin_file follows symlinks too).
    std::error_code ec;
    resolved = std::filesystem::weakly_canonical(path, ec).string();
    if (!ec && !resolved.empty()) {
      fd = platform::open_fd(resolved, plugin_open_flags);
    }
  }
  if (fd < 0) {
    const int open_errno = errno;  // capture before formatting clobbers it
    const auto why = std::format(
        "cannot open {}: {}", path.string(), std::strerror(open_errno));
    return std::unexpected(OpenError {.sealed = false, .detail = why});
  }
  struct ::stat st {};
  const bool same_inode = ::fstat(fd, &st) == 0
      && (!before.valid
          || (static_cast<std::uint64_t>(st.st_dev) == before.dev
              && static_cast<std::uint64_t>(st.st_ino) == before.ino));
  if (!same_inode) {
    (void)::close(fd);
    return std::unexpected(OpenError {
        .sealed = false,
        .detail = std::format(
            "{} was replaced while it was being checked (verify→dlopen race)",
            path.string()),
    });
  }
  // $ORIGIN in the plugin's RUNPATH: the loader would expand it to
  // /proc/<pid>/fd (the link-map name below), so the libraries the plugin
  // finds next to itself (the release tarball's libhighs.so.1 beside the
  // HiGHS plugin) are loaded first, by full path, from the plugin's real
  // directory; its DT_NEEDED is then satisfied by soname.  Each such
  // library keeps its own $ORIGIN (libhighs -> libhighs_extras, HiPO).
  {
    const std::filesystem::path opened_path =
        resolved.empty() ? path : std::filesystem::path {resolved};
    std::error_code canon_ec;
    const auto canon = std::filesystem::weakly_canonical(opened_path, canon_ec);
    const auto& real = canon_ec ? opened_path : canon;
    if (auto elf = read_elf_identity(real)) {
      for (const auto& dep :
           origin_dependencies(elf->needed, elf->runpath, real.parent_path()))
      {
        // The preload runs the library's constructors: admit it on the
        // plugin's own terms first (#1214), refusing the plugin otherwise.
        if (auto why = origin_dependency_problem(dep); !why.empty()) {
          std::ignore = platform::close_fd(fd);
          return std::unexpected(OpenError {
              .sealed = false,
              .detail = std::format("refusing $ORIGIN dependency {} of {}: {}",
                                    dep.string(),
                                    path.string(),
                                    why),
          });
        }
        if (platform::dynlib_open(dep, platform::dynlib_now_local) == nullptr) {
          SPDLOG_WARN("plugin {}: cannot preload {} ($ORIGIN): {}",
                      path.string(),
                      dep.string(),
                      platform::dynlib_last_error());
        } else {
          SPDLOG_DEBUG(
              "plugin {}: preloaded {} ($ORIGIN)", path.string(), dep.string());
        }
      }
    }
  }
  // /proc/<pid>/fd, not /proc/self/fd: gdb resolves link-map names in
  // its own process, where /proc/self/fd/<n> is its event pipe (hang).
  const auto proc = platform::proc_fd_path(fd);
  void* h = platform::dynlib_open(proc.c_str(), platform::dynlib_now_local);
  if (h == nullptr) {
    std::ignore = platform::close_fd(fd);
    return std::unexpected(OpenError {
        .sealed = false,
        .detail = platform::dynlib_last_error(),
    });
  }
  // The descriptor must outlive the mapping it pinned: the object's
  // link-map name IS "/proc/<pid>/fd/<n>", and the identity checks
  // resolve that path through the descriptor's /proc symlink — which
  // dangles the moment it is closed (the solver library of a
  // statically-linked vendor plugin would read as a foreign
  // /proc/<pid>/fd path and be refused).  Deliberately leaked, like
  // every plugin handle (never dlclose()d, solver_registry.cpp).
  platform::keep_fd_open(fd);
  return h;
#else
  // Residual (documented in plugin_loader.hpp): macOS has no
  // dlopen-able /proc/<pid>/fd equivalent — the by-path dlopen keeps the
  // historic verify→dlopen window there.
  std::ignore = before;
  void* h = platform::dynlib_open(path, platform::dynlib_now_local);
  if (h == nullptr) {
    return std::unexpected(OpenError {
        .sealed = false,
        .detail = platform::dynlib_last_error(),
    });
  }
  return h;
#endif
}

void* raw_symbol(void* handle, const char* name) noexcept
{
  return platform::dynlib_symbol(handle, name);
}

IntegrityDecision check_build_tag(void* handle,
                                  const std::filesystem::path& path,
                                  const PluginIntegrityPolicy& policy,
                                  std::string* tag_out)
{
  using tag_fn = const char* (*)();
  auto* tag = symbol<tag_fn>(handle, "gtopt_plugin_build_tag");
  const char* t = tag != nullptr ? tag() : nullptr;
  if (tag_out != nullptr) {
    *tag_out = t != nullptr ? std::string {t} : std::string {};
  }
  return check_plugin_build_tag(
      path.string(),
      build_info().build_tag,
      t != nullptr ? std::optional<std::string_view> {t} : std::nullopt,
      policy);
}

void log_warning(const IntegrityDecision& d)
{
  if (d.verdict == IntegrityVerdict::warn) {
    SPDLOG_WARN("{}", d.message);
  }
}

}  // namespace plugin_load

}  // namespace gtopt
