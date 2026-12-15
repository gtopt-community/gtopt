/**
 * @file      compressed_text_file.cpp
 * @brief     Read a text input file that may be stored gzip / zstd compressed
 * @date      2026-12-05
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/compressed.h>
#include <arrow/io/interfaces.h>
#include <arrow/util/compression.h>
#include <gtopt/compressed_text_file.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/path_sandbox_arrow.hpp>

namespace gtopt
{

namespace
{

constexpr auto text_read_chunk = static_cast<int64_t>(1U << 20U);

/// The (decompressing when the name says so) input stream of @p path,
/// opened through the sandbox.  @p codec keeps the codec alive.
[[nodiscard]] arrow::Result<std::shared_ptr<arrow::io::InputStream>>
open_text_input(const std::filesystem::path& path,
                std::unique_ptr<arrow::util::Codec>& codec)
{
  ARROW_ASSIGN_OR_RAISE(const auto file, sandbox_open_readable(path.string()));
  const auto ext = path.extension().string();
  if (ext != ".gz" && ext != ".zst") {
    return std::shared_ptr<arrow::io::InputStream> {file};
  }
  ARROW_ASSIGN_OR_RAISE(
      codec,
      arrow::util::Codec::Create(ext == ".gz" ? arrow::Compression::GZIP
                                              : arrow::Compression::ZSTD));
  ARROW_ASSIGN_OR_RAISE(
      auto input, arrow::io::CompressedInputStream::Make(codec.get(), file));
  return std::shared_ptr<arrow::io::InputStream> {std::move(input)};
}

/// Read @p input to its end, handing each chunk to @p append.  Enforces
/// @p max_bytes on the running (decompressed) total.  The capacity error
/// names the limit and how to raise it: it is the message a decompression
/// bomb (a small `.gz` / `.zst` expanding without bound) trips.
template<typename Append>
[[nodiscard]] arrow::Status drain_text_input(
    arrow::io::InputStream& input,
    const std::filesystem::path& path,
    std::optional<std::uint64_t> max_bytes,
    const Append& append)
{
  std::uint64_t total = 0;
  while (true) {
    ARROW_ASSIGN_OR_RAISE(const auto chunk, input.Read(text_read_chunk));
    if (chunk->size() == 0) {
      break;
    }
    total += static_cast<std::uint64_t>(chunk->size());
    if (max_bytes && total > *max_bytes) {
      return arrow::Status::CapacityError(std::format(
          "{}: content exceeds the input size limit of {} bytes "
          "(options.resource_limits.max_input_file_size; raise it, or set "
          "it to <= 0 for unlimited)",
          path.string(),
          *max_bytes));
    }
    ARROW_RETURN_NOT_OK(append(*chunk));
  }
  return input.Close();
}

}  // namespace

bool is_compressed_text_file(const std::filesystem::path& path) noexcept
{
  // native() is a wide string on Windows: compare the ASCII suffix
  // character by character (no conversion, no allocation)
  const auto& native = path.native();
  const auto ends_with = [&native](std::string_view suffix) noexcept
  {
    return native.size() >= suffix.size()
        && std::ranges::equal(
               suffix,
               native | std::views::drop(native.size() - suffix.size()),
               [](char a, auto b) { return static_cast<decltype(b)>(a) == b; });
  };
  return ends_with(".gz") || ends_with(".zst");
}

std::optional<std::filesystem::path> text_file_stem(
    const std::filesystem::path& path, std::string_view base_ext)
{
  const auto name = path.filename().string();
  // Longest suffix first (`.json.zst` before `.json`).
  for (const auto codec : std::views::reverse(text_codec_suffixes)) {
    const auto suffix = std::string {base_ext} + std::string {codec};
    if (name.size() > suffix.size() && name.ends_with(suffix)) {
      return path.parent_path() / name.substr(0, name.size() - suffix.size());
    }
  }
  return std::nullopt;
}

std::vector<std::filesystem::path> existing_text_file_variants(
    const std::filesystem::path& stem, std::string_view base_ext)
{
  std::vector<std::filesystem::path> out;
  for (const auto codec : text_codec_suffixes) {
    auto path = stem;
    path += base_ext;
    path += codec;
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) {
      out.push_back(std::move(path));
    }
  }
  return out;
}

void warn_shadowed_text_variants(
    std::string_view kind,
    const std::vector<std::filesystem::path>& variants,
    const std::filesystem::path& chosen)
{
  if (variants.size() < 2) {
    return;
  }
  std::string others;
  for (const auto& v : variants) {
    if (v != chosen) {
      others += others.empty() ? "" : ", ";
      others += v.filename().string();
    }
  }
  SPDLOG_WARN(
      "{} '{}': reading it and ignoring its other variant(s) {}; remove "
      "the stale one(s)",
      kind,
      chosen.string(),
      others);
}

std::filesystem::path resolve_text_file(const std::filesystem::path& path,
                                        std::string_view base_ext,
                                        std::string_view kind)
{
  const auto stem = text_file_stem(path, base_ext);
  if (!stem) {
    return path;
  }
  const auto variants = existing_text_file_variants(*stem, base_ext);
  if (variants.empty()) {
    return path;
  }
  const auto chosen = std::ranges::find(variants, path) != variants.end()
      ? path
      : variants.front();
  warn_shadowed_text_variants(kind, variants, chosen);
  return chosen;
}

std::filesystem::path resolve_json_file(const std::filesystem::path& path)
{
  return resolve_text_file(path, ".json", "JSON");
}

arrow::Result<std::shared_ptr<arrow::Buffer>> slurp_text_file(
    const std::filesystem::path& path, std::optional<std::uint64_t> max_bytes)
{
  std::unique_ptr<arrow::util::Codec> codec;
  ARROW_ASSIGN_OR_RAISE(const auto input, open_text_input(path, codec));
  arrow::BufferBuilder builder;
  ARROW_RETURN_NOT_OK(
      drain_text_input(*input,
                       path,
                       max_bytes,
                       [&builder](const arrow::Buffer& chunk)
                       { return builder.Append(chunk.data(), chunk.size()); }));
  return builder.Finish();
}

std::expected<std::string, std::string> read_text_file(
    const std::filesystem::path& path, std::optional<std::uint64_t> max_bytes)
{
  std::string text;
  const auto status = [&] -> arrow::Status
  {
    std::unique_ptr<arrow::util::Codec> codec;
    ARROW_ASSIGN_OR_RAISE(const auto input, open_text_input(path, codec));
    return drain_text_input(*input,
                            path,
                            max_bytes,
                            [&text](const arrow::Buffer& chunk)
                            {
                              text.append(
                                  chunk.data_as<char>(),
                                  static_cast<std::size_t>(chunk.size()));
                              return arrow::Status::OK();
                            });
  }();
  if (!status.ok()) {
    return std::unexpected(
        std::format("{}: {}", path.string(), status.ToString()));
  }
  return text;
}

}  // namespace gtopt
