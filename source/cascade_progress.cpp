/**
 * @file      cascade_progress.cpp
 * @brief     Read/write the cascade resume checkpoint files.
 *
 * JSON I/O through daw_json_link (never by hand): the file is read
 * into plain structs whose members are all optional (a missing member
 * keeps its default, an unknown one is ignored,
 * `json/json_cascade_progress.hpp`), after the strict check of the
 * syntax, the member types and the integer ranges
 * (`validate_json_strict`, `JsonStrictRoot::cascade_progress`).
 */

#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <gtopt/atomic_file.hpp>
#include <gtopt/cascade_progress.hpp>
#include <gtopt/json/json_cascade_progress.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_strict.hpp>
#include <gtopt/json/json_write.hpp>
#include <gtopt/path_sandbox.hpp>

namespace gtopt
{

namespace
{

[[nodiscard]] constexpr auto status_to_string(CascadeLevelStatus s) noexcept
    -> std::string_view
{
  switch (s) {
    case CascadeLevelStatus::pending:
      return "pending";
    case CascadeLevelStatus::in_progress:
      return "in_progress";
    case CascadeLevelStatus::done:
      return "done";
  }
  return "pending";
}

[[nodiscard]] auto string_to_status(std::string_view s) noexcept
    -> CascadeLevelStatus
{
  if (s == "done") {
    return CascadeLevelStatus::done;
  }
  if (s == "in_progress") {
    return CascadeLevelStatus::in_progress;
  }
  return CascadeLevelStatus::pending;
}

// ─── Atomic write helper ───────────────────────────────────────────────────

[[nodiscard]] auto write_atomic(const std::filesystem::path& path,
                                const std::string& payload)
    -> std::expected<void, Error>
{
  // Shared helper: unique temporary next to the file (same file system,
  // so no cross-device fallback is needed), fsync, rename.
  if (auto written = write_file_atomic(path, payload); !written) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message = std::move(written.error()),
    });
  }
  return {};
}

[[nodiscard]] auto read_file(const std::filesystem::path& path)
    -> std::expected<std::string, Error>
{
  const auto in = sandbox_ifstream(path, std::ios::binary);
  if (!in) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message = std::format("open '{}' for read failed", path.string()),
    });
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  if (!in.eof() && in.fail()) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message = std::format("read '{}' failed", path.string()),
    });
  }
  return ss.str();
}

}  // namespace

// ─── CascadeLevelFingerprint ────────────────────────────────────────────────

auto describe_fingerprint_change(const CascadeLevelFingerprint& before,
                                 const CascadeLevelFingerprint& now)
    -> std::string
{
  std::string out;
  const auto add = [&out](std::string_view name, const auto& b, const auto& n)
  {
    if (b == n) {
      return;
    }
    if (!out.empty()) {
      out += ", ";
    }
    out += std::format("{} {} -> {}", name, b, n);
  };
  add("max_iterations", before.max_iterations, now.max_iterations);
  add("min_iterations", before.min_iterations, now.min_iterations);
  add("convergence_tol", before.convergence_tol, now.convergence_tol);
  add("stationary_tol", before.stationary_tol, now.stationary_tol);
  add("stationary_window", before.stationary_window, now.stationary_window);
  add("stationary_lb_tol", before.stationary_lb_tol, now.stationary_lb_tol);
  add("stationary_stop_with_fcuts",
      before.stationary_stop_with_fcuts,
      now.stationary_stop_with_fcuts);
  add("simulation_mode", before.simulation_mode, now.simulation_mode);
  return out;
}

// ─── CascadeProgress: JSON (daw_json_link) ─────────────────────────────────

namespace
{

using cascade_progress_detail::ProgressFile;
using cascade_progress_detail::ProgressLevelFile;

[[nodiscard]] auto to_file(const CascadeProgress& p) -> ProgressFile
{
  std::vector<ProgressLevelFile> levels;
  levels.reserve(p.levels.size());
  for (const auto& l : p.levels) {
    levels.push_back(ProgressLevelFile {
        .index = l.index,
        .name = l.name,
        .status = std::string {status_to_string(l.status)},
        .converged = l.converged,
        .iters = l.iters,
        .global_iter_after = l.global_iter_after,
        .cuts_file = l.cuts_file,
        .options = l.options.transform(
            [](const CascadeLevelFingerprint& f)
            {
              return cascade_progress_detail::ProgressLevelOptionsFile {
                  .max_iterations = f.max_iterations,
                  .min_iterations = f.min_iterations,
                  .convergence_tol = f.convergence_tol,
                  .stationary_tol = f.stationary_tol,
                  .stationary_window = f.stationary_window,
                  .stationary_lb_tol = f.stationary_lb_tol,
                  .stationary_stop_with_fcuts = f.stationary_stop_with_fcuts,
                  .simulation_mode = f.simulation_mode,
              };
            }),
    });
  }
  return ProgressFile {
      .schema_version = p.schema_version,
      .run_id = p.run_id,
      .levels = std::move(levels),
  };
}

[[nodiscard]] auto from_file(const ProgressFile& f) -> CascadeProgress
{
  CascadeProgress p;
  p.schema_version = f.schema_version.value_or(p.schema_version);
  p.run_id = f.run_id.value_or(std::string {});
  const auto levels = f.levels.value_or(std::vector<ProgressLevelFile> {});
  p.levels.reserve(levels.size());
  for (const auto& l : levels) {
    CascadeProgressLevel level;
    level.index = l.index.value_or(0);
    level.name = l.name.value_or(std::string {});
    // An unrecognised status string falls back to pending.
    level.status = string_to_status(l.status.value_or(std::string {}));
    level.converged = l.converged.value_or(false);
    level.iters = l.iters.value_or(0);
    level.global_iter_after = l.global_iter_after.value_or(Index {-1});
    level.cuts_file = l.cuts_file.value_or(std::string {});
    // A partial `options` object still fingerprints: a missing member
    // keeps the default, so it compares as changed, never as equal.
    level.options = l.options.transform(
        [](const cascade_progress_detail::ProgressLevelOptionsFile& o)
        {
          return CascadeLevelFingerprint {
              .max_iterations = o.max_iterations.value_or(-1),
              .min_iterations = o.min_iterations.value_or(-1),
              .convergence_tol = o.convergence_tol.value_or(-1.0),
              .stationary_tol = o.stationary_tol.value_or(-1.0),
              .stationary_window = o.stationary_window.value_or(-1),
              .stationary_lb_tol = o.stationary_lb_tol.value_or(-1.0),
              // A checkpoint from before the option: its level stopped
              // under the stricter rule, so it is not re-entered.
              .stationary_stop_with_fcuts =
                  o.stationary_stop_with_fcuts.value_or(true),
              .simulation_mode = o.simulation_mode.value_or(false),
          };
        });
    p.levels.push_back(std::move(level));
  }
  return p;
}

[[nodiscard]] auto invalid_progress(const std::filesystem::path& path,
                                    std::string_view what) -> Error
{
  return Error {
      .code = ErrorCode::InvalidInput,
      .message = std::format("CascadeProgress: {}: {}", path.string(), what),
  };
}

}  // namespace

auto save_cascade_progress(const CascadeProgress& progress,
                           const std::filesystem::path& path)
    -> std::expected<void, Error>
{
  std::string json;
  try {
    namespace opts = daw::json::options;
    json = gtopt::to_json_text(
        to_file(progress),
        "cascade progress",
        opts::output_flags<opts::SerializationFormat::Pretty,
                           opts::IndentationType::Space2>);
  } catch (const std::exception& e) {
    return std::unexpected(Error {
        .code = ErrorCode::InternalError,
        .message = std::format("CascadeProgress: serialise: {}", e.what()),
    });
  }
  json += '\n';
  return write_atomic(path, json);
}

auto load_cascade_progress(const std::filesystem::path& path)
    -> std::expected<CascadeProgress, Error>
{
  auto text = read_file(path);
  if (!text) {
    return std::unexpected(text.error());
  }
  // RFC 8259 syntax, member types and integer ranges first (daw wraps
  // out-of-range integers and does not check the members it skips), then
  // the typed parse.
  if (auto err = validate_json_strict(*text, JsonStrictRoot::cascade_progress))
  {
    return std::unexpected(invalid_progress(path, *err));
  }
  try {
    const auto file = daw::json::from_json<ProgressFile>(json_document(*text),
                                                         BoundedParsePolicy);
    return from_file(file);
  } catch (const daw::json::json_exception& e) {
    return std::unexpected(invalid_progress(path, std::string {e.reason()}));
  } catch (const std::exception& e) {
    return std::unexpected(invalid_progress(path, e.what()));
  }
}

}  // namespace gtopt
