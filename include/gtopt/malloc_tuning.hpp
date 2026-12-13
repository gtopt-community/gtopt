/**
 * @file      malloc_tuning.hpp
 * @brief     Opt-in allocator tuning of the standalone binary (jemalloc THP)
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * jemalloc reads its options once, at the first allocation, long before
 * `main`: a command-line flag cannot change them in the running process.
 * `--malloc-thp` (or `$GTOPT_MALLOC_THP=1`) therefore makes the launcher
 * put `thp:always,metadata_thp:always` in front of `$MALLOC_CONF` and
 * execute itself again, once.  This header holds the pure decision logic
 * (unit tested); `standalone/source/main.cpp` does the exec.
 *
 * Default: off.  Without the flag nothing here changes the environment
 * or the process.
 */

#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace gtopt
{

/// Command-line flag: `--malloc-thp`, `--malloc-thp=<bool>` or
/// `--malloc-thp <bool>` (like every boolean gtopt flag, so put the bare
/// flag last or before another option, not before the planning file).
inline constexpr std::string_view malloc_thp_flag = "--malloc-thp";

/// Environment switch with the same meaning as the flag (the flag wins).
inline constexpr std::string_view malloc_thp_env = "GTOPT_MALLOC_THP";

/// Set by the launcher before it executes itself again, so the second
/// process (and any gtopt it starts) does not exec a third time.
inline constexpr std::string_view malloc_thp_applied_env =
    "GTOPT_MALLOC_THP_APPLIED";

/// The jemalloc options the switch adds.
inline constexpr std::string_view malloc_thp_conf =
    "thp:always,metadata_thp:always";

/// Parse a boolean switch value exactly as the option parser does
/// (`1/0`, `true/false`, `yes/no`, `on/off`, lower case).  nullopt for
/// anything else.
[[nodiscard]] std::optional<bool> parse_malloc_switch(
    std::string_view value) noexcept;

/// True when the run asks for transparent huge pages: the last
/// `--malloc-thp` of @p args decides; without the flag,
/// @p env_value (`$GTOPT_MALLOC_THP`, nullptr when unset) does.  A value
/// that is not a boolean counts as "not requested" (the option parser
/// reports the bad flag value later).
[[nodiscard]] bool malloc_thp_requested(std::span<const std::string> args,
                                        const char* env_value) noexcept;

/// `$MALLOC_CONF` for the re-executed process: `malloc_thp_conf` in
/// front of @p current_conf.  jemalloc applies the options of one string
/// left to right, so a `thp:` / `metadata_thp:` the user already had in
/// `$MALLOC_CONF` still wins, and every other user option is kept.
[[nodiscard]] std::string malloc_conf_with_thp(std::string_view current_conf);

/// What the launcher has to do about `--malloc-thp`.
enum class MallocThpAction : std::uint8_t
{
  none,  ///< not requested: leave the process alone
  reexec,  ///< requested, not applied yet: set the environment and exec
  applied,  ///< requested and this process already runs with it
};

struct MallocThpPlan
{
  MallocThpAction action {MallocThpAction::none};
  /// Value of `$MALLOC_CONF` to set before the exec (`reexec` only).
  std::string malloc_conf {};
};

/// Decide the action from the arguments and the three environment values
/// (nullptr when unset): `$GTOPT_MALLOC_THP`, `$GTOPT_MALLOC_THP_APPLIED`
/// and `$MALLOC_CONF`.  Pure: reads and changes nothing.
[[nodiscard]] MallocThpPlan plan_malloc_thp(std::span<const std::string> args,
                                            const char* env_thp,
                                            const char* env_applied,
                                            const char* env_malloc_conf);

/// The active mode of `/sys/kernel/mm/transparent_hugepage/enabled`
/// (`always`, `madvise` or `never`) parsed from the text of that file
/// (`always [madvise] never`).  nullopt when no mode is bracketed.
[[nodiscard]] std::optional<std::string> active_thp_mode(
    std::string_view sysfs_text);

}  // namespace gtopt
