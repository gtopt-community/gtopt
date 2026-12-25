/**
 * @file      solver_build_info.hpp
 * @brief     Plugin-exported identity: solver-library versions and build tag
 * @date      2026-11-25
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Two OPTIONAL C entry points a solver plugin may export so that
 * `SolverRegistry` can verify it is loading the plugin it expects, linked
 * to the solver library it was compiled against:
 *
 *  - `int gtopt_solver_build_info(const char* solver, SolverBuildInfo* out,
 *    int out_size)` — the solver version from the headers the plugin was
 *    COMPILED with, the version reported by the library actually loaded at
 *    RUNTIME, and an address inside that library (the registry resolves it
 *    with `dladdr` / `dl_iterate_phdr` into a path and an ELF build-id).
 *    The host passes its OWN `sizeof(SolverBuildInfo)` as @p out_size and
 *    the plugin writes at most that many bytes (see
 *    `versioned_pod_write`): a plugin built against NEWER gtopt headers —
 *    whose POD grew — can then never overflow the host's smaller buffer.
 *  - `const char* gtopt_plugin_build_tag()` — the gtopt build the plugin
 *    belongs to (`<git describe>+<build-tree id>`), compared with the
 *    host's own tag.
 *  - `int gtopt_solver_version_pin(const char* solver, SolverVersionPin*,
 *    int out_size)` — the solver release this gtopt is PINNED to (CMake
 *    `GTOPT_<SOLVER>_PIN_VERSION`, e.g. HiGHS 1.16.0: the goldens are
 *    generated with it) and whether the plugin was built with
 *    `-DGTOPT_<SOLVER>_ALLOW_UNPINNED=ON`.  The registry refuses a solver
 *    whose RUNTIME library is not the pinned release (see
 *    `check_solver_version_pin`).  A separate entry point rather than new
 *    `SolverBuildInfo` fields, so an older host never receives a struct
 *    larger than the one it allocated.
 *  - `int gtopt_plugin_linked_libraries(int* struct_version,
 *    const SolverLinkedLibrary** out)` — the identity (soname, GNU
 *    build-id, else SHA-256, and path) of every shared library the plugin
 *    was LINKED against, recorded at build time and compiled into the
 *    plugin (cmake_local/PluginLinkedLibraries.cmake, every plugin gets it
 *    from `gtopt_add_solver_plugin`).  The registry compares the solver
 *    library actually mapped in the process with it, so a foreign library
 *    that reports the right version (LD_LIBRARY_PATH / LD_PRELOAD) is
 *    refused (see `check_solver_library_identity`).
 *  - `int gtopt_solver_library_detail(const char* solver,
 *    SolverLibraryDetail* out, int out_size)` — what the solver library
 *    says about its own build, for `gtopt --version` / `--solvers`: a
 *    one-line description (HiGHS: "HiGHS 1.16.1 (gtopt-community/HiGHS-dse
 *    gtopt-1.16.1-dse.5, githash 47258c7ee, HiPO)") and the build id the
 *    library exposes (HiGHS: its githash).  Purely informative: never a
 *    reason to refuse a plugin (internal #1120).
 *
 * All are optional: plugins that predate them still load (with a
 * warning), so adding them does not by itself bump
 * `k_solver_abi_version`.  The POD carries its own `struct_version` so it
 * can grow the same way `SolverResourceDescriptor` does; the bounded
 * write is what makes that growth safe across a plugin/host header skew
 * (the 2026-12 audit P1: a plugin writing `sizeof(its struct)` into the
 * host's buffer overflowed it before any check could run).
 *
 * Both versioned entry points return:
 *  - `0` — @p solver unknown, or @p out null;
 *  - `-1` — @p out_size cannot hold even the leading `struct_version`, so
 *    no version can be reported (a host that small predates the whole
 *    entry point: treat as an ABI refusal);
 *  - `> 0` — the `struct_version` written (bytes written:
 *    `min(out_size, sizeof(the plugin's POD))`; the version field is
 *    leading, so the host always sees it).  The host accepts only
 *    `1 .. k_*_version` and refuses anything newer.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>

namespace gtopt
{

/// Current layout version of @ref SolverBuildInfo.
inline constexpr int k_solver_build_info_version = 1;

/// Solver-library identity reported by a plugin (C-compatible POD).
/// Version components are `-1` when unknown.
struct SolverBuildInfo
{
  int struct_version {0};
  int compiled_major {-1};
  int compiled_minor {-1};
  int compiled_patch {-1};
  int runtime_major {-1};
  int runtime_minor {-1};
  int runtime_patch {-1};
  /// Address of a function or object that lives in the solver library
  /// (e.g. `&highsVersionMajor`).  When the library is linked statically
  /// into the plugin it resolves to the plugin itself.  May be nullptr.
  const void* library_anchor {nullptr};
};

/// Current layout version of @ref SolverVersionPin.
inline constexpr int k_solver_version_pin_version = 1;

/// Solver release a plugin is pinned to (C-compatible POD).  Version
/// components are `-1` when the plugin is not pinned.
struct SolverVersionPin
{
  int struct_version {0};
  int pinned_major {-1};
  int pinned_minor {-1};
  int pinned_patch {-1};
  /// 1 when the plugin was built with `-DGTOPT_<SOLVER>_ALLOW_UNPINNED=ON`:
  /// a runtime library other than the pinned one is then only a warning.
  int allow_unpinned {0};
};

/// Bounded plugin→host POD write: copies `min(out_size, sizeof(Pod))`
/// bytes of @p value into @p out and returns the `struct_version` it
/// carries.  `0` when @p out is null or @p out_size is not positive; `-1`
/// when the buffer cannot even hold the leading `struct_version` (nothing
/// is written in that case).  The version field is leading by contract,
/// so on success the host can always read it, validate it against the
/// versions it knows, and only then touch the remaining fields — which
/// are exactly the prefix both sides agree on when the plugin's POD is
/// the larger one.
template<typename Pod>
  requires std::is_trivially_copyable_v<Pod>
[[nodiscard]] inline int versioned_pod_write(const Pod& value,
                                             void* out,
                                             int out_size) noexcept
{
  if (out == nullptr || out_size <= 0) {
    return 0;
  }
  constexpr std::size_t k_version_prefix =
      offsetof(Pod, struct_version) + sizeof(int);
  if (static_cast<std::size_t>(out_size) < k_version_prefix) {
    return -1;  // cannot even report a version: refuse, write nothing
  }
  const std::size_t n =
      std::min(static_cast<std::size_t>(out_size), sizeof(Pod));
  std::memcpy(out, &value, n);
  return value.struct_version;
}

/// Is @p version — as returned by a bounded versioned-POD entry point —
/// a layout this gtopt knows how to read?  Only `1 .. @p latest` are
/// known; `0` (unknown solver / null out), negative values (buffer too
/// small for even the version field) and anything above @p latest (a
/// plugin built against newer gtopt headers) must all be refused.
[[nodiscard]] inline constexpr bool versioned_layout_known(int version,
                                                           int latest) noexcept
{
  return version >= 1 && version <= latest;
}

/// `gtopt_solver_build_info`: writes at most @p out_size bytes of the
/// identity POD into @p out and returns the `struct_version` written, `0`
/// when @p solver_name is unknown or @p out is null, `-1` when @p out_size
/// cannot hold even the leading `struct_version` (see
/// `versioned_pod_write`).  @p out_size is the HOST's
/// `sizeof(SolverBuildInfo)`, never the plugin's.
using solver_plugin_build_info_fn = int (*)(const char* solver_name,
                                            SolverBuildInfo* out,
                                            int out_size);

/// `gtopt_solver_version_pin`: writes at most @p out_size bytes of the pin
/// POD into @p out and returns the `struct_version` written, `0` when
/// @p solver_name is unknown or @p out is null, `-1` when @p out_size
/// cannot hold even the leading `struct_version` (see
/// `versioned_pod_write`).  @p out_size is the HOST's
/// `sizeof(SolverVersionPin)`, never the plugin's.
using solver_plugin_version_pin_fn = int (*)(const char* solver_name,
                                             SolverVersionPin* out,
                                             int out_size);

/// Current layout version of @ref SolverLibraryDetail.
inline constexpr int k_solver_library_detail_version = 1;

/// Self-description of the solver library a plugin loaded (C-compatible
/// POD of fixed-size, NUL-terminated character arrays; empty when
/// unknown).  Informative only (`gtopt --version` / `--solvers`, the run
/// log): the integrity checks never read it.
struct SolverLibraryDetail
{
  int struct_version {0};
  /// One line naming the library and its build, e.g. "HiGHS 1.16.1
  /// (gtopt-community/HiGHS-dse gtopt-1.16.1-dse.5, githash 47258c7ee,
  /// HiPO)" or "CLP 1.17.10".
  std::array<char, 256> description {};
  /// The build id the library itself exposes (HiGHS: `highsGithash()`),
  /// "" when it exposes none.
  std::array<char, 64> build {};
};

/// Copy @p text into the fixed array @p out, truncated to `N - 1`
/// characters and always NUL-terminated (plugin side).
template<std::size_t N>
inline void copy_c_text(std::array<char, N>& out,
                        std::string_view text) noexcept
{
  static_assert(N > 0);
  const std::size_t n = std::min(text.size(), N - 1);
  std::copy_n(text.data(), n, out.data());
  std::fill(out.begin() + static_cast<std::ptrdiff_t>(n), out.end(), '\0');
}

/// Read a fixed array written by @ref copy_c_text (host side): stops at
/// the first NUL and never reads past the array, so a plugin that wrote
/// no terminator cannot make the host over-read.
template<std::size_t N>
[[nodiscard]] inline std::string read_c_text(const std::array<char, N>& text)
{
  const auto* end = std::find(text.begin(), text.end(), '\0');
  return {text.begin(), end};
}

/// `gtopt_solver_library_detail`: writes at most @p out_size bytes of the
/// detail POD into @p out and returns the `struct_version` written, `0`
/// when @p solver_name is unknown or @p out is null, `-1` when @p out_size
/// cannot hold even the leading `struct_version` (see
/// `versioned_pod_write`).  @p out_size is the HOST's
/// `sizeof(SolverLibraryDetail)`, never the plugin's.
using solver_plugin_library_detail_fn = int (*)(const char* solver_name,
                                                SolverLibraryDetail* out,
                                                int out_size);

/// Current layout version of @ref SolverLinkedLibrary.
inline constexpr int k_solver_linked_library_version = 1;

/// Identity of one shared library a plugin was linked against, recorded at
/// build time (C-compatible POD; empty strings when unknown).
struct SolverLinkedLibrary
{
  const char* soname;  ///< DT_SONAME (else the file name)
  const char* build_id;  ///< lowercase hex GNU build-id, "" if none
  const char* sha256;  ///< SHA-256 of the file, only when it has no build-id
  const char* path;  ///< real path of the file the plugin was linked with
};

/// `gtopt_plugin_linked_libraries`: sets @p *out to the plugin's array of
/// linked libraries and @p *struct_version to its layout version, and
/// returns the number of entries.
using solver_plugin_linked_libraries_fn =
    int (*)(int* struct_version, const SolverLinkedLibrary** out);

/// `gtopt_plugin_build_tag`: NUL-terminated build tag of the plugin.
using solver_plugin_build_tag_fn = const char* (*)();

}  // namespace gtopt
