/**
 * @file      plugin_loader.hpp
 * @brief     One loader for every dlopen'd gtopt plugin kind (LP/MIP
 *            solvers, NLP, sparse LU, future oracles)
 * @date      2026-12-07
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The sequence every plugin goes through was written three times
 * (solver_registry.cpp, nlp_registry.cpp, sparse_lu.cpp).  It lives here
 * once, as steps a registry composes in its own order and with its own
 * messages (the messages are part of the user interface and pinned by
 * tests):
 *
 *   discover    `<dir>/<prefix>*<suffix>` files, closed-by-default dirs
 *               (closed_runtime.hpp, docs/security.md#closed-by-default)
 *   pre-load    sealed install listing, world-writable file / directory,
 *               ELF build-id against the build-id manifest
 *   open        dlopen RTLD_NOW | RTLD_LOCAL; sealed: from the descriptor
 *               verified against the signed install manifest
 *   post-load   typed entry points, the ABI version of the versioned C
 *               table (`extern "C"` returning a struct with an `abi`
 *               field, or an `*_abi_version` function), the build tag
 *
 * `PluginLoader<Kind>` bundles the steps for a kind:
 *
 * @code{.cpp}
 *   struct OracleKind
 *   {
 *     static constexpr std::string_view label = "stability oracle plugin";
 *     static constexpr std::string_view prefix = "libgtopt_oracle_";
 *     using Entry = const gtopt_oracle_ops* (*)();
 *     static constexpr const char* entry_symbol = "gtopt_oracle_ops";
 *     static bool accepts(const gtopt_oracle_ops& t)
 *     {
 *       return t.abi == GTOPT_ORACLE_ABI;
 *     }
 *   };
 *   auto table = PluginLoader<OracleKind>::load(path, plugin_check_policy());
 * @endcode
 *
 * Handles are never dlclose()d, accepted or refused: plugin code may still
 * be referenced during static destruction, and libraries a plugin pulls
 * in (UCX libucm under an MPI-built MUMPS / SCIP) hook mmap / dlopen and
 * crash once unmapped.
 */

#pragma once

#include <concepts>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtopt/platform/platform.hpp>
#include <gtopt/plugin_integrity.hpp>

namespace gtopt
{

namespace sealed
{
struct TrustedFiles;
}  // namespace sealed

// ── Integrity policy (process-wide) ─────────────────────────────────────

/// Override the plugin check mode for this process (CLI `--plugin-check`);
/// `std::nullopt` clears it.  Applies to plugins loaded after the call.
void set_plugin_check_mode(std::optional<PluginCheckMode> mode) noexcept;

/// Effective mode and its source.  Precedence: `--plugin-trust strict`
/// (forces error) > `--plugin-check` > `$GTOPT_PLUGIN_CHECK` > compiled
/// default (`k_default_plugin_check_mode`).
[[nodiscard]] std::pair<PluginCheckMode, PluginCheckSource>
effective_plugin_check();

/// The policy every plugin kind checks with.
[[nodiscard]] PluginIntegrityPolicy plugin_check_policy();

/// Why the plugin at @p path must not be loaded (the file or its directory
/// is world-writable), or an empty string when its location is acceptable.
[[nodiscard]] std::string_view insecure_plugin_location(
    const std::filesystem::path& path);

// ── Steps ───────────────────────────────────────────────────────────────

/// Step at which a plugin was refused.
enum class PluginLoadStage : std::uint8_t
{
  sealed_listing,  ///< not in the signed install manifest
  insecure_location,  ///< world-writable file or directory
  build_id,  ///< ELF build-id against the manifest
  open,  ///< dlopen (or the sealed verified open) failed
  missing_symbol,  ///< a required entry point is absent
  abi_mismatch,  ///< the versioned table / ABI function disagrees
  build_tag,  ///< another gtopt build
  /// `--plugin-trust strict` ownership / mode, the plugin allow-list or
  /// the signed run policy refused it (before dlopen)
  trust,
};

[[nodiscard]] std::string_view to_string(PluginLoadStage s) noexcept;

/// A refused plugin: the step and the full message.
struct PluginRefusal
{
  PluginLoadStage stage {PluginLoadStage::open};
  std::string message {};
};

namespace plugin_load
{

/// Regular files `<dir>/<prefix>*<suffix>`, weakly canonical, in directory
/// order, skipping those already in @p known.  @p dir itself (canonical)
/// is appended to @p searched when given.
[[nodiscard]] std::vector<std::filesystem::path> discover(
    const std::filesystem::path& dir,
    std::string_view prefix,
    std::string_view suffix,
    std::span<const std::filesystem::path> known = {},
    std::vector<std::string>* searched = nullptr);

/// Under a sealed gtopt, why @p path may not be loaded (not listed in the
/// signed install manifest); empty when loadable or not sealed.
[[nodiscard]] std::string sealed_listing_problem(
    const std::filesystem::path& path);

/// The admission checks every solver plugin already went through, for
/// every other kind (NLP, sparse LU, oracles; #1214): under
/// `--plugin-trust strict` the file and its directory must be owned by
/// root or this user and not group- or world-writable; with
/// `$GTOPT_PLUGIN_ALLOWLIST` its SHA-256 must be listed; the installed
/// admission hook (the signed run policy) must accept it.  "" = admitted.
[[nodiscard]] std::string trust_problem(const std::filesystem::path& path);

/// Why a library a plugin pulls in through `$ORIGIN` in its RUNPATH
/// (`origin_dependencies`, preloaded by `open` before the plugin) may not
/// be loaded; "" when it may.  The location checks of the plugin itself
/// apply (`insecure_plugin_location`: no world-writable file or
/// directory) and, under `--plugin-trust strict`, its ownership rule
/// (root or this user, not group- or world-writable; #1214): the
/// preload runs the library's constructors, so it is admitted on the
/// same terms as the plugin.
[[nodiscard]] std::string origin_dependency_problem(
    const std::filesystem::path& dep);

/// The trust a plugin's vendor library is checked under (see
/// `vendor_library_dir`).
struct VendorLibraryTrust
{
  bool strict {false};  ///< `--plugin-trust strict`
  bool sealed {false};  ///< a sealed gtopt (`sealed::active()`)
  /// Sealed: the running install's trusted files; nullptr = none usable
  /// (everything is refused).
  const sealed::TrustedFiles* trusted {nullptr};
  unsigned euid {0};  ///< the user gtopt runs as
};

/// This process's: `plugin_trust_mode_from_env()`, `sealed::active()`,
/// `sealed::running_trusted_files()` and the effective uid.
[[nodiscard]] VendorLibraryTrust running_vendor_library_trust();

/// The directory from which a plugin's vendor SDK may dlopen
/// @p file_name, when the SDK finds it through the environment variable
/// @p env_name (= @p env_value, "" when unset) and the plugin loaded the
/// SDK library itself from @p sdk_dir (MindOpt: `$LIBMILP_PATH` ->
/// `libmindoptmilp.so`, next to `libmindopt.so`; #1214 H11).
///
/// Standard trust: the variable as set, else @p sdk_dir (unchanged
/// behaviour).  Strict or sealed: the only trusted location is
/// @p sdk_dir — a variable naming another directory is refused — and
/// `<dir>/<file_name>`, when it exists, must pass the checks every other
/// plugin dependency passes: strict, `plugin_ownership_problem` (owner
/// root or this user, not group- / world-writable, nor its directory);
/// sealed, `sealed::listing_problem` (secure path, listed in the signed
/// install manifest; the caller then loads it with
/// `sealed::dlopen_running`, which also checks its hash).  The error
/// names the variable and the check that refused it.
[[nodiscard]] std::expected<std::filesystem::path, std::string>
vendor_library_dir(std::string_view env_name,
                   std::string_view env_value,
                   const std::filesystem::path& sdk_dir,
                   std::string_view file_name,
                   const VendorLibraryTrust& trust);

/// Result of the pre-load identity check (ELF build-id, or the LC_UUID
/// of a Mach-O plugin on macOS).
struct BuildIdCheck
{
  /// false: neither a readable ELF nor Mach-O (dlopen will report a
  /// clearer error); the decision is then `ok`.
  bool elf_read {false};
  std::string elf_error {};
  std::string build_id {};
  IntegrityDecision decision {};
};

/// Build-id of @p path against its build-id manifest, under @p policy.
[[nodiscard]] BuildIdCheck check_build_id(const std::filesystem::path& path,
                                          const PluginIntegrityPolicy& policy);

/// Why `open` failed.
struct OpenError
{
  bool sealed {false};  ///< the sealed verified open refused it
  std::string detail {};  ///< sealed refusal reason, or the dlerror text
};

/// Identity (device + inode) of the plugin file taken BEFORE the pre-load
/// checks read it.  `open` compares the descriptor it is about to dlopen
/// against this snapshot, so a file swapped between the checks and the
/// dlopen is caught (the verify→dlopen TOCTOU, audit 2026-12 P1).  The
/// sealed loader needs none of this: it verifies and loads from one
/// descriptor already.  `valid == false`: no snapshot (the caller is
/// happy with the weaker, by-path load).
struct PluginFileSnapshot
{
  std::uint64_t dev {0};
  std::uint64_t ino {0};
  bool valid {false};
};

/// `stat()` identity of @p path ("" device/inode when it cannot be stat'd
/// or is not a regular file).  Take this BEFORE any pre-load check opens
/// the file and pass it to `plugin_load::open`.
[[nodiscard]] PluginFileSnapshot snapshot_plugin_file(
    const std::filesystem::path& path);

/// dlopen(@p path, RTLD_NOW | RTLD_LOCAL); sealed: verified against the
/// signed install manifest and loaded from the verified descriptor.
///
/// Linux (not sealed): the race-free port of the sealed-loader pattern —
/// @p path is opened `O_RDONLY | O_CLOEXEC | O_NOFOLLOW`, the descriptor
/// is compared against @p before (a swap between the checks and this call
/// is refused), and the dlopen runs on `/proc/<pid>/fd/<n>` of the pinned
/// descriptor, so nothing swapped afterwards can change what is loaded.
/// Other platforms keep the by-path dlopen (documented residual: no
/// /proc/<pid>/fd equivalent is dlopen-able there).
[[nodiscard]] std::expected<void*, OpenError> open(
    const std::filesystem::path& path, const PluginFileSnapshot& before = {});

/// dlsym; nullptr when absent.
[[nodiscard]] void* raw_symbol(void* handle, const char* name) noexcept;

/// Typed dlsym: POSIX returns `void*` and the object-to-function pointer
/// conversion is only spelled as reinterpret_cast.
template<typename Fn>
  requires std::is_pointer_v<Fn>
    && std::is_function_v<std::remove_pointer_t<Fn>>
[[nodiscard]] Fn symbol(void* handle, const char* name) noexcept
{
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  return reinterpret_cast<Fn>(raw_symbol(handle, name));
}

/// The plugin's `gtopt_plugin_build_tag()` against this binary's build
/// tag, under @p policy.  @p tag_out gets the plugin's tag (empty when it
/// exports none).
[[nodiscard]] IntegrityDecision check_build_tag(
    void* handle,
    const std::filesystem::path& path,
    const PluginIntegrityPolicy& policy,
    std::string* tag_out = nullptr);

/// Log a `warn` decision at warning level (a `refuse` is returned to the
/// caller, an `ok` is silent).
void log_warning(const IntegrityDecision& d);

}  // namespace plugin_load

/// "<label> <path>: <detail>" (with `k_plugin_refused_marker` for the
/// integrity stages): the default refusal message of a kind.
[[nodiscard]] std::string default_plugin_refusal(
    std::string_view label,
    PluginLoadStage stage,
    const std::filesystem::path& path,
    std::string_view detail);

/// `sealed::load_refusal(label, path, why)` (sealed_mode.hpp).
[[nodiscard]] std::string sealed_refusal(std::string_view label,
                                         const std::filesystem::path& path,
                                         std::string_view why);

// ── Kind ────────────────────────────────────────────────────────────────

/// A plugin kind: a log label ("NLP plugin") and the file name prefix
/// (`libgtopt_nlp_`); optionally `suffix` (default
/// `platform::plugin_suffix`) and
/// `refusal_message(stage, path, detail)` (default
/// `default_plugin_refusal`).
template<typename Kind>
concept PluginKind = requires {
  { Kind::label } -> std::convertible_to<std::string_view>;
  { Kind::prefix } -> std::convertible_to<std::string_view>;
};

/// A plugin kind with a versioned C table: `extern "C" const Table*
/// <entry_symbol>(void)`, accepted when `Kind::accepts(table)` (its `abi`
/// field equals the host's, and whatever else the kind pins).
template<typename Kind>
concept PluginTableKind = PluginKind<Kind> && requires {
  { Kind::entry_symbol } -> std::convertible_to<const char*>;
  typename Kind::Entry;
  requires std::is_pointer_v<typename Kind::Entry>;
  requires std::is_function_v<std::remove_pointer_t<typename Kind::Entry>>;
  requires requires(const std::remove_cvref_t<std::remove_pointer_t<
                        std::invoke_result_t<typename Kind::Entry>>>& t) {
    { Kind::accepts(t) } -> std::convertible_to<bool>;
  };
};

namespace detail
{
template<typename Kind>
struct plugin_table
{
  using type = void;
};

template<PluginTableKind Kind>
struct plugin_table<Kind>
{
  using type = std::remove_cvref_t<
      std::remove_pointer_t<std::invoke_result_t<typename Kind::Entry>>>;
};
}  // namespace detail

/// The standard sequence for a kind: pre-load checks, open, entry point,
/// table ABI, build tag.  Registries with extra steps (the solver
/// registry: trust mode, allow-list, run policy, run manifest) compose
/// the `plugin_load` steps themselves.
template<PluginKind Kind>
class PluginLoader
{
public:
  /// The table type of a `PluginTableKind`, void otherwise.
  using Table = typename detail::plugin_table<Kind>::type;

  /// The `<prefix>*<suffix>` files of @p dir.
  [[nodiscard]] static std::vector<std::filesystem::path> discover(
      const std::filesystem::path& dir,
      std::span<const std::filesystem::path> known = {},
      std::vector<std::string>* searched = nullptr)
  {
    return plugin_load::discover(dir, Kind::prefix, suffix(), known, searched);
  }

  /// Pre-load checks then open.  The handle, or why it is refused.
  [[nodiscard]] static std::expected<void*, PluginRefusal> open(
      const std::filesystem::path& path, const PluginIntegrityPolicy& policy)
  {
    // Identity of the file BEFORE any check below reads it: `open`
    // refuses a plugin swapped between these checks and its dlopen
    // (audit 2026-12, P1 — the verify→dlopen TOCTOU).
    const auto before = plugin_load::snapshot_plugin_file(path);
    if (auto why = plugin_load::sealed_listing_problem(path); !why.empty()) {
      return std::unexpected(PluginRefusal {
          .stage = PluginLoadStage::sealed_listing,
          .message = sealed_refusal(Kind::label, path, why),
      });
    }
    if (auto why = insecure_plugin_location(path); !why.empty()) {
      return refuse(PluginLoadStage::insecure_location, path, why);
    }
    if (auto why = plugin_load::trust_problem(path); !why.empty()) {
      return refuse(PluginLoadStage::trust, path, why);
    }
    const auto id = plugin_load::check_build_id(path, policy);
    if (id.decision.verdict == IntegrityVerdict::refuse) {
      return std::unexpected(PluginRefusal {
          .stage = PluginLoadStage::build_id,
          .message = id.decision.message,
      });
    }
    plugin_load::log_warning(id.decision);
    auto h = plugin_load::open(path, before);
    if (!h) {
      if (h.error().sealed) {
        return std::unexpected(PluginRefusal {
            .stage = PluginLoadStage::open,
            .message = sealed_refusal(Kind::label, path, h.error().detail),
        });
      }
      return refuse(PluginLoadStage::open, path, h.error().detail);
    }
    return *h;
  }

  /// Post-load checks of an open handle: build tag, entry point, table
  /// ABI.  The table, or why it is refused (the handle stays open).
  [[nodiscard]] static std::expected<const Table*, PluginRefusal> table(
      void* handle,
      const std::filesystem::path& path,
      const PluginIntegrityPolicy& policy)
    requires PluginTableKind<Kind>
  {
    const auto d = plugin_load::check_build_tag(handle, path, policy);
    if (d.verdict == IntegrityVerdict::refuse) {
      return std::unexpected(PluginRefusal {
          .stage = PluginLoadStage::build_tag,
          .message = d.message,
      });
    }
    plugin_load::log_warning(d);
    const auto entry =
        plugin_load::symbol<typename Kind::Entry>(handle, Kind::entry_symbol);
    if (entry == nullptr) {
      return refuse(PluginLoadStage::missing_symbol, path, Kind::entry_symbol);
    }
    const auto* t = entry();
    // The table's ABI field (and anything else the kind pins, e.g. the
    // backend id of a sparse LU table) must match this binary.
    if (t == nullptr || !Kind::accepts(*t)) {
      return refuse(PluginLoadStage::abi_mismatch, path, "ABI mismatch");
    }
    return t;
  }

  /// `open` then `table`.
  [[nodiscard]] static std::expected<const Table*, PluginRefusal> load(
      const std::filesystem::path& path, const PluginIntegrityPolicy& policy)
    requires PluginTableKind<Kind>
  {
    auto h = open(path, policy);
    if (!h) {
      return std::unexpected(std::move(h.error()));
    }
    return table(*h, path, policy);
  }

  [[nodiscard]] static constexpr std::string_view suffix() noexcept
  {
    if constexpr (requires { Kind::suffix; }) {
      return Kind::suffix;
    } else {
      return platform::plugin_suffix;
    }
  }

private:
  [[nodiscard]] static std::unexpected<PluginRefusal> refuse(
      PluginLoadStage stage,
      const std::filesystem::path& path,
      std::string_view detail)
  {
    if constexpr (requires {
                    {
                      Kind::refusal_message(stage, path, detail)
                    } -> std::convertible_to<std::string>;
                  })
    {
      return std::unexpected(PluginRefusal {
          .stage = stage,
          .message = Kind::refusal_message(stage, path, detail),
      });
    } else {
      return std::unexpected(PluginRefusal {
          .stage = stage,
          .message = default_plugin_refusal(Kind::label, stage, path, detail),
      });
    }
  }
};

}  // namespace gtopt
