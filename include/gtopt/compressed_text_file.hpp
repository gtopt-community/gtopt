/**
 * @file      compressed_text_file.hpp
 * @brief     Read a text input file that may be stored gzip / zstd compressed
 * @date      2026-12-05
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One logical text input `<stem><base>` (`x.csv`, `x.json`) may be stored
 * as `<stem><base>`, `<stem><base>.gz` or `<stem><base>.zst`.  Readers take
 * the first that exists in that order (plain wins) and warn when several
 * exist; a name given with an explicit `.gz` / `.zst` suffix is read as
 * given.  The content is decompressed in memory (Arrow
 * `CompressedInputStream`) through the path sandbox, so parsers see the
 * exact text of the plain file; an optional byte cap applies to the
 * DECOMPRESSED size (a small `.zst` cannot bypass an input size limit).
 * The gtopt input readers pass
 * `ResourceLimits::default_max_input_file_size` (8 GiB) when the operator
 * did not set `options.resource_limits.max_input_file_size`, so a
 * decompression bomb is rejected by default; a nullopt `max_bytes` here
 * means "no cap" (an explicit `max_input_file_size <= 0`).
 *
 * Used by the CSV readers (`csv_table_writer.hpp`) and the JSON input
 * readers (planning files, `system_file`, JSON `user_constraint_file`).
 * See docs/input-data.md, "Compressed input files".
 */

#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#if GTOPT_USE_ARROW
#  include <arrow/buffer.h>
#  include <arrow/result.h>
#endif

namespace gtopt
{

/// Codec suffixes appended to a base extension, in reader precedence:
/// plain, gzip, zstd.
inline constexpr std::array<std::string_view, 3> text_codec_suffixes {
    "",
    ".gz",
    ".zst",
};

/// JSON input file suffixes in reader precedence.
inline constexpr std::array<std::string_view, 3> json_file_suffixes {
    ".json",
    ".json.gz",
    ".json.zst",
};

/// True when the file name of @p path ends with `.gz` or `.zst`.
[[nodiscard]] bool is_compressed_text_file(
    const std::filesystem::path& path) noexcept;

/// `<stem>` when the file name of @p path is `<stem><base_ext>`,
/// `<stem><base_ext>.gz` or `<stem><base_ext>.zst` (non-empty stem), else
/// nullopt.
[[nodiscard]] std::optional<std::filesystem::path> text_file_stem(
    const std::filesystem::path& path, std::string_view base_ext);

/// The existing variants `<stem><base_ext>{,.gz,.zst}`, in precedence.
[[nodiscard]] std::vector<std::filesystem::path> existing_text_file_variants(
    const std::filesystem::path& stem, std::string_view base_ext);

/// Warn when @p variants holds more than one file: @p kind ("CSV",
/// "JSON") file @p chosen is read, the others are ignored.
void warn_shadowed_text_variants(
    std::string_view kind,
    const std::vector<std::filesystem::path>& variants,
    const std::filesystem::path& chosen);

/// Resolve the named text file @p path of base extension @p base_ext:
/// @p path when it exists, else the first existing variant of the same
/// stem (`x.json` named, only `x.json.zst` stored reads the latter).  A
/// warning names the ignored variants when several exist.  Any other
/// name, or no existing variant, returns @p path unchanged (the caller
/// then reports it missing under the name it asked for).
[[nodiscard]] std::filesystem::path resolve_text_file(
    const std::filesystem::path& path,
    std::string_view base_ext,
    std::string_view kind);

/// `resolve_text_file(path, ".json", "JSON")`.
[[nodiscard]] std::filesystem::path resolve_json_file(
    const std::filesystem::path& path);

/// The whole content of @p path (NOT resolved: the caller resolves),
/// opened through the path sandbox; a `.gz` / `.zst` name is decompressed.
/// With @p max_bytes the decompressed size is capped (CapacityError).
#if GTOPT_USE_ARROW
[[nodiscard]] arrow::Result<std::shared_ptr<arrow::Buffer>> slurp_text_file(
    const std::filesystem::path& path, std::optional<std::uint64_t> max_bytes);
#endif

/// As `slurp_text_file`, as a std::string (read straight into the string,
/// no intermediate buffer); errors are "<path>: <reason>".
[[nodiscard]] std::expected<std::string, std::string> read_text_file(
    const std::filesystem::path& path,
    std::optional<std::uint64_t> max_bytes = std::nullopt);

}  // namespace gtopt
