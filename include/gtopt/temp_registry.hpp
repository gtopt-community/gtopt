/**
 * @file      temp_registry.hpp
 * @brief     Process-wide registry of gtopt's live temporary files and
 *            directories, removed on every exit path
 * @date      2026-12-05
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * gtopt leaves no temporary behind: every NAMED temporary
 * it creates -- the staging file `.<name>.tmp` of a result stream, the
 * named `.<name>.<pid>.XXXXXX.tmp` of the atomic writer, the cascade's
 * private hand-off directory -- is tracked here from creation until its
 * commit or abandon, and `cleanup_all()` removes whatever is still
 * tracked:
 *
 *  - on a normal or error exit (`std::atexit`, installed with the first
 *    `track`);
 *  - on `std::terminate` (a wrapper of the previous handler: cleanup, then
 *    the previous handler, which aborts);
 *  - on the signal manager's forced exit (third SIGTERM / second Ctrl-C)
 *    and its `signal_handling = os` pass-through, from the dispatcher
 *    THREAD (not an async signal handler): `SignalManager::set_exit_cleanup`
 *    is pointed at `cleanup_all_noexcept` by gtopt_main;
 *  - graceful and fast stops return through the normal exit path.
 *
 * What cannot run any code (SIGKILL, power loss, a crash signal) is
 * covered by the anonymous `O_TMPFILE` staging (nothing named exists
 * until the commit) and by the start-up sweep (`fio::sweep_stale`).
 *
 * Kept on purpose: a partial result file of an interrupted write-out when
 * `keep_partial_outputs = true` (untracked by its writer).
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>

namespace gtopt::temp_registry
{

enum class TempKind : std::uint8_t
{
  file,
  directory,  ///< removed recursively
};

/// Track @p path (absolute or relative to the cwd at the time of the
/// call; stored absolute).  Thread-safe, never throws.
void track(const std::filesystem::path& path,
           TempKind kind = TempKind::file) noexcept;

/// Stop tracking @p path (committed, abandoned or deliberately kept).
void untrack(const std::filesystem::path& path) noexcept;

/// Remove every tracked path and forget it.  Idempotent; thread-safe.
/// @p wait: block on the registry lock (normal exit); false = give up
/// after a short try (terminate / forced exit: never hang on a lock
/// another thread may hold).  Returns the number of paths removed.
std::size_t cleanup_all(bool wait = true) noexcept;

/// `cleanup_all(false)` as a plain function pointer (signal manager).
void cleanup_all_noexcept() noexcept;

/// Number of tracked paths (tests).
[[nodiscard]] std::size_t tracked_count() noexcept;

/// Whether @p path is tracked (tests).
[[nodiscard]] bool is_tracked(const std::filesystem::path& path) noexcept;

/// Install the atexit / terminate hooks (idempotent; `track` does it).
void install_exit_hooks() noexcept;

}  // namespace gtopt::temp_registry
