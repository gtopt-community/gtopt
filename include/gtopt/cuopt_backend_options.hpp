/**
 * @file      cuopt_backend_options.hpp
 * @brief     Pluggable basis-LU and crossover backend options for cuOpt.
 * @date      2026-12-17
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * cuOpt's pluggable solver settings (`simplex_factor_backend`:
 * native | gtlu, and `crossover_backend`: native | highs | off) can be set
 * per case in the sibling tuning file (`solvers/cuopt.cfg` or legacy
 * `cuopt.prm`, next to `solver_options.param_file`) or per process through
 * `GTOPT_CUOPT_SIMPLEX_FACTOR_BACKEND` / `GTOPT_CUOPT_CROSSOVER_BACKEND`.
 *
 * Precedence (lowest to highest):
 *   cuOpt default (native) < cuopt.cfg / cuopt.prm < GTOPT_CUOPT_* env
 *   < cuOpt's own CUOPT_SIMPLEX_FACTOR_BACKEND / CUOPT_CROSSOVER_BACKEND env.
 *
 * When `crossover_backend = highs` is selected, cuOpt loads the HiGHS/IPX
 * crossover C ABI (`highs_xover_*`, ABI v1) dynamically from the libhighs
 * named by `crossover_highs_library` (an absolute path; it searches
 * nowhere).  Unless the tuning file names one, gtopt passes the libhighs of
 * its own HiGHS plugin (`cuopt_highs_library`).  `probe_cuopt_highs_xover`
 * mirrors the lookup on that file so gtopt can warn once (even with solver
 * logging off) when it does not export `highs_xover_*`: cuOpt then degrades
 * to its native crossover and the solve proceeds normally.
 *
 * Header-only and free of cuOpt headers, so the policy is unit-tested on
 * any host; the plugin static_asserts the key names against constants.h.
 */

#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include <gtopt/solver_cfg.hpp>

namespace gtopt
{

/// cuOpt C-API names of the pluggable backend settings.
inline constexpr std::string_view k_cuopt_simplex_factor_backend =
    "simplex_factor_backend";
inline constexpr std::string_view k_cuopt_crossover_backend =
    "crossover_backend";
/// Clean-up of a non-optimal HiGHS crossover vertex (cuOpt fork commit
/// 4b507511); used only with `crossover_backend = highs`.
inline constexpr std::string_view k_cuopt_crossover_highs_cleanup =
    "crossover_highs_cleanup";
/// Absolute path of the libhighs whose crossover cuOpt loads; used only
/// with `crossover_backend = highs`.
inline constexpr std::string_view k_cuopt_crossover_highs_library =
    "crossover_highs_library";

/// gtopt environment overrides (sibling of GTOPT_CUOPT_METHOD).
inline constexpr const char* k_cuopt_factor_backend_env =
    "GTOPT_CUOPT_SIMPLEX_FACTOR_BACKEND";
inline constexpr const char* k_cuopt_crossover_backend_env =
    "GTOPT_CUOPT_CROSSOVER_BACKEND";

inline constexpr auto cuopt_factor_backend_entries =
    std::to_array<EnumEntry<int>>({
        {.name = "native", .value = 0},
        {.name = "gtlu", .value = 1},
        {.name = "cuopt", .value = 0, .is_alias = true},
    });

inline constexpr auto cuopt_crossover_backend_entries =
    std::to_array<EnumEntry<int>>({
        {.name = "native", .value = 0},
        {.name = "highs", .value = 1},
        {.name = "off", .value = 2},
        {.name = "cuopt", .value = 0, .is_alias = true},
        {.name = "none", .value = 2, .is_alias = true},
    });

/// `crossover_highs_cleanup`: 0 none, 1 HiGHS primal simplex inside
/// libhighs (cuOpt's default), 2 cuOpt primal simplex phase 2.
inline constexpr auto cuopt_crossover_highs_cleanup_entries =
    std::to_array<EnumEntry<int>>({
        {.name = "none", .value = 0},
        {.name = "highs", .value = 1},
        {.name = "cuopt", .value = 2},
        {.name = "off", .value = 0, .is_alias = true},
    });

/// Enum tables merged into the plugin's `cuopt_cfg_enum_keys`.
[[nodiscard]] inline auto cuopt_backend_enum_keys()
    -> std::array<SolverCfgEnumKey, 3>
{
  return {{
      {.key = k_cuopt_simplex_factor_backend,
       .entries = cuopt_factor_backend_entries},
      {.key = k_cuopt_crossover_backend,
       .entries = cuopt_crossover_backend_entries},
      {.key = k_cuopt_crossover_highs_cleanup,
       .entries = cuopt_crossover_highs_cleanup_entries},
  }};
}

/// Append validated `GTOPT_CUOPT_*` overrides to @p pairs (applied after
/// the tuning-file pairs, so they win). Unknown symbolic values are
/// dropped with the same expected-names warning as tuning files.
template<typename GetEnv>
inline void apply_cuopt_backend_env_overrides(SolverCfgPairs& pairs,
                                              GetEnv&& get_env)
{
  const auto keys = cuopt_backend_enum_keys();
  for (const auto& [env_name, key_index] :
       {std::pair {k_cuopt_factor_backend_env, std::size_t {0}},
        std::pair {k_cuopt_crossover_backend_env, std::size_t {1}}})
  {
    const char* raw = get_env(env_name);
    if (raw == nullptr || raw[0] == '\0') {
      continue;
    }
    const auto& spec = keys[key_index];
    if (const auto translated =
            translate_solver_cfg_value(std::span {&spec, 1}, spec.key, raw))
    {
      pairs.emplace_back(std::string {spec.key}, *translated);
    }
  }
}

/// The libhighs of gtopt's own HiGHS plugin: the first existing file, in the
/// order of the plugins' RPATH, of `<plugin_dir>/libhighs.so.1`, @p built_with
/// (what CMake linked, "" if none) and `<prefix>/lib/libhighs.so.1` of an
/// install (`plugin_dir` = `<prefix>/lib/gtopt/plugins`).  Never a search
/// path; "" when none exists.
[[nodiscard]] inline std::filesystem::path cuopt_highs_library(
    const std::filesystem::path& plugin_dir,
    const std::filesystem::path& built_with)
{
  constexpr std::string_view name = "libhighs.so.1";
  for (const auto& file :
       {
           plugin_dir / name,
           built_with,
           plugin_dir.parent_path().parent_path() / name,
       })
  {
    std::error_code ec;
    if (file.is_absolute() && std::filesystem::is_regular_file(file, ec)) {
      return file;
    }
  }
  return {};
}

/// With `crossover_backend = highs` and no `crossover_highs_library` in
/// @p pairs, append @p library.  Returns the library cuOpt will load: the
/// caller's own one, @p library, or "" (none, or another crossover).
inline std::string apply_cuopt_highs_library(
    SolverCfgPairs& pairs, const std::filesystem::path& library)
{
  std::string_view backend;
  std::string given;
  for (const auto& [key, value] : pairs) {
    if (key == k_cuopt_crossover_backend) {
      backend = value;
    } else if (key == k_cuopt_crossover_highs_library) {
      given = value;
    }
  }
  if (backend != "1") {
    return {};
  }
  if (given.empty() && !library.empty()) {
    given = library.string();
    pairs.emplace_back(std::string {k_cuopt_crossover_highs_library}, given);
  }
  return given;
}

/// What decides gtopt's default for an unset `crossover_backend`.
struct CuOptCrossoverDefaultInputs
{
  bool is_mip {false};  ///< integer model: cuOpt's own default stays
  bool crossover {true};  ///< crossover requested for this solve
  bool chosen_elsewhere {false};  ///< cuOpt's own environment variable is set
  bool highs_available {false};  ///< gtopt's libhighs exports the ABI
  bool key_supported {false};  ///< the loaded cuOpt accepts the key
};

/// Default crossover of an LP: `highs` when neither the tuning file nor the
/// environment names one and both libraries support it.  Returns true when
/// the pair was added; otherwise @p pairs is left as it is.
[[nodiscard]] inline bool apply_cuopt_crossover_default(
    SolverCfgPairs& pairs, const CuOptCrossoverDefaultInputs& in)
{
  if (in.is_mip || !in.crossover || in.chosen_elsewhere || !in.highs_available
      || !in.key_supported)
  {
    return false;
  }
  for (const auto& [key, value] : pairs) {
    if (key == k_cuopt_crossover_backend) {
      return false;
    }
  }
  pairs.emplace_back(std::string {k_cuopt_crossover_backend}, "1");
  return true;
}

/// Extra hint when an older cuOpt (without pluggable backends) rejects one
/// of the keys; the plugin logs it and continues with cuOpt's default.
[[nodiscard]] inline std::optional<std::string> cuopt_backend_rejection_hint(
    std::string_view key)
{
  if (key == k_cuopt_simplex_factor_backend) {
    return "loaded cuOpt does not support simplex_factor_backend "
           "(needs CUOPT_GTLU_FACTOR=ON build); using cuOpt's native LU";
  }
  if (key == k_cuopt_crossover_backend) {
    return "loaded cuOpt does not support crossover_backend "
           "(needs pluggable-crossover cuOpt build); using native crossover";
  }
  if (key == k_cuopt_crossover_highs_cleanup) {
    return "loaded cuOpt does not support crossover_highs_cleanup "
           "(needs a cuOpt build with the HiGHS crossover clean-up); "
           "using cuOpt's default";
  }
  if (key == k_cuopt_crossover_highs_library) {
    return "loaded cuOpt does not support crossover_highs_library; "
           "it looks for libhighs by its own rules";
  }
  return std::nullopt;
}

/// Result of probing a libhighs for the HiGHS crossover ABI.
struct CuOptHighsXoverProbe
{
  bool available {false};
  std::string build_info;
  std::string warning;
};

/// Probe `highs_xover_abi_version` / `highs_xover_build_info` /
/// `highs_xover_compute` through @p find_symbol (typically `dlsym` on
/// the handle of the libhighs cuOpt will load). Missing symbols or an ABI other
/// than v1 yield `available = false` plus a warning; cuOpt falls back to native
/// crossover.
template<typename FindSymbol>
[[nodiscard]] inline CuOptHighsXoverProbe probe_cuopt_highs_xover(
    FindSymbol&& find_symbol)
{
  using version_fn = std::uint32_t (*)();
  using info_fn = const char* (*)();
  // POSIX dlsym returns an object pointer that holds a function address.
  // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
  const auto version =
      reinterpret_cast<version_fn>(find_symbol("highs_xover_abi_version"));
  const auto info =
      reinterpret_cast<info_fn>(find_symbol("highs_xover_build_info"));
  // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
  const auto compute = find_symbol("highs_xover_compute");
  if (version == nullptr || info == nullptr || compute == nullptr) {
    return {
        .available = false,
        .build_info = {},
        .warning =
            "cuOpt crossover_backend=highs: libhighs does not export "
            "highs_xover_* (ABI v1); cuOpt degrades to native crossover",
    };
  }
  if (version() != 1U) {
    return {
        .available = false,
        .build_info = info() != nullptr ? info() : "",
        .warning =
            "cuOpt crossover_backend=highs: unsupported highs_xover ABI "
            "version (expected 1); cuOpt degrades to native crossover",
    };
  }
  return {
      .available = true,
      .build_info = info() != nullptr ? info() : "",
      .warning = {},
  };
}

}  // namespace gtopt
