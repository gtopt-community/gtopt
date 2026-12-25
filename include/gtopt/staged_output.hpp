/**
 * @file      staged_output.hpp
 * @brief     Result streams written under a staging name, committed by a
 * rename, with the confidential-mode hook
 * @date      2026-12-07
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Part of gtopt_core.  The policy that decides whether an output is
 * written plain, sealed (`<path>.gtseal`) or omitted belongs to the
 * confidential mode (libgtopt, confidential_mode.cpp); it reaches this
 * layer through `OutputSealHook`, installed by confidential_mode.cpp at
 * static initialisation.  Fail-safe: the mode can only be active in a
 * process that links confidential_mode.cpp, and that object installs
 * the hook before `main`; without it every output is plain, which is
 * then the only possible policy.
 */

#pragma once

#include <expected>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#if GTOPT_USE_ARROW
namespace arrow::io
{
class OutputStream;
}  // namespace arrow::io
namespace gtopt
{
/// The staged-output stream: `arrow::io::OutputStream` with Arrow ON.
using OutputStreamPtr = std::shared_ptr<arrow::io::OutputStream>;
}  // namespace gtopt
#else
#  include <gtopt/output_sink.hpp>  // IWYU pragma: export
#endif

namespace gtopt
{

/// An output opened under a staging name: the bytes go to
/// `staging`, a hidden sibling `.<name>.tmp` of the final file, which is
/// renamed to `path` only once the stream closed successfully
/// (`commit_staged_output`).  A failed or interrupted write therefore never
/// leaves a valid-looking file under the final name; readers skip the
/// hidden `.tmp` (pyarrow datasets ignore `.`-prefixed files, globs on
/// `<field>_s<S>...` do not match it).
struct StagedOutputStream
{
  OutputStreamPtr stream;
  /// The final file: `<path>` or `<path>.gtseal` (sealed).
  std::string path;
  /// The file being written; empty when nothing goes to disk (an output
  /// omitted by the confidential policy).  With anonymous staging it is
  /// only the logical name (certificate key, logs): no file has it.
  std::string staging;
  /// Anonymous (`O_TMPFILE`) staging: the descriptor the commit links
  /// under the final name; null for named staging.
  struct AnonymousFile
  {
    int fd {-1};
    AnonymousFile() = default;
    explicit AnonymousFile(int f) noexcept
        : fd(f)
    {
    }
    AnonymousFile(const AnonymousFile&) = delete;
    AnonymousFile& operator=(const AnonymousFile&) = delete;
    AnonymousFile(AnonymousFile&&) = delete;
    AnonymousFile& operator=(AnonymousFile&&) = delete;
    ~AnonymousFile();
  };
  std::shared_ptr<const AnonymousFile> anonymous {};
};

/// `output_anonymous_staging`: stage result streams as
/// anonymous `O_TMPFILE` inodes.  Effective when set or when confidential
/// mode is active; where unsupported the named staging is used, with one
/// WARNING per process.
void set_output_anonymous_staging(bool on) noexcept;
[[nodiscard]] bool output_anonymous_staging_effective() noexcept;

/// The staging name of @p final_path: `<dir>/.<file name>.tmp`.
[[nodiscard]] std::filesystem::path staging_path_of(
    const std::filesystem::path& final_path);

/// Open `<path>` for output under the staging name of the final file:
/// plain, or `<path>.gtseal` behind a sealing stream when every output is
/// encrypted; the stream hashes the CIPHERTEXT for the certificate (the
/// sealing policy, role and output certificate follow the FINAL name).
[[nodiscard]] std::expected<StagedOutputStream, std::string>
open_staged_output_stream(std::string_view path, bool confidential = false);

/// After the stream (and every stream layered on it) closed successfully:
/// rename the staging file to the final name, replacing an older file, and
/// move its output-certificate entry along.
[[nodiscard]] std::expected<void, std::string> commit_staged_output(
    const StagedOutputStream& out);

/// A failed write: close the stream when still open (no footer is added by
/// the caller), delete the staging file and drop its certificate entry.
/// Never throws.
void abandon_staged_output(const StagedOutputStream& out) noexcept;

/// An interrupted file kept on purpose (`keep_partial_outputs = true`):
/// give an anonymous staging file its hidden staging name so it survives;
/// no-op for named staging.
[[nodiscard]] std::expected<void, std::string> keep_staged_output(
    const StagedOutputStream& out);

/// How the confidential mode wants one output written.
enum class StagedOutputPolicy : unsigned char
{
  plain,  ///< plaintext
  sealed,  ///< `<path><suffix>` behind the hook's sealing stream
  omitted,  ///< not written: the bytes go nowhere
};

/// The confidential-mode side of `open_staged_output_stream`.  Every
/// member is required.
struct OutputSealHook
{
  /// Policy of the output @p path (`confidential`: the caller marked it
  /// confidential, e.g. the per-offer audit).
  StagedOutputPolicy (*policy)(std::string_view path, bool confidential);
  /// File-name suffix of a sealed output (`.gtseal`).
  std::string_view sealed_suffix;
  /// Wrap @p inner (the hashed file stream) in a sealing stream for the
  /// output whose plaintext name is @p plain_path.
  std::expected<OutputStreamPtr, std::string> (*seal)(
      OutputStreamPtr inner, std::string_view plain_path);
  /// The mode forces anonymous staging (it is active).
  bool (*force_anonymous)() noexcept;
};

/// Install the hook (confidential_mode.cpp, static init); nullptr
/// removes it.  @p hook must outlive every output.
void set_output_seal_hook(const OutputSealHook* hook) noexcept;

/// The installed hook, nullptr when none.
[[nodiscard]] const OutputSealHook* output_seal_hook() noexcept;

}  // namespace gtopt
