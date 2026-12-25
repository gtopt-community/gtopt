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
#include <tuple>
#include <utility>
#include <vector>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#  include <arrow/io/compressed.h>
#  include <arrow/io/interfaces.h>
#  include <arrow/util/compression.h>
#endif
#include <gtopt/compressed_text_file.hpp>
#include <gtopt/logging.hpp>
#if GTOPT_USE_ARROW
#  include <gtopt/path_sandbox_arrow.hpp>
#else
#  include <cerrno>
#  include <cstring>

#  include <fcntl.h>
#  include <gtopt/path_sandbox.hpp>
#  include <gtopt/platform/posix_io.hpp>
#  include <unistd.h>
#  include <zlib.h>
#  include <zstd.h>
#endif

namespace gtopt
{

#if GTOPT_USE_ARROW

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

#endif  // GTOPT_USE_ARROW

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

#if GTOPT_USE_ARROW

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

#else  // GTOPT_USE_ARROW — the native bounded reader (issue #1053)

namespace
{

/// The cap error text (the decompression-bomb trip message, same wording
/// as the Arrow backend's CapacityError).
[[nodiscard]] auto cap_error(const std::filesystem::path& path,
                             std::uint64_t max_bytes) -> std::string
{
  return std::format(
      "{}: content exceeds the input size limit of {} bytes "
      "(options.resource_limits.max_input_file_size; raise it, or set "
      "it to <= 0 for unlimited)",
      path.string(),
      max_bytes);
}

/// Closes the descriptor of `read_text_file` on every way out.
class TextInputFd
{
public:
  explicit TextInputFd(int fd) noexcept
      : m_fd_(fd)
  {
  }
  TextInputFd(const TextInputFd&) = delete;
  TextInputFd(TextInputFd&&) = delete;
  TextInputFd& operator=(const TextInputFd&) = delete;
  TextInputFd& operator=(TextInputFd&&) = delete;
  ~TextInputFd() { std::ignore = platform::close_fd(m_fd_); }

private:
  int m_fd_;
};

/// fd-reading helpers of `read_text_file` below.
[[nodiscard]] auto read_all(const std::filesystem::path& path,
                            int fd,
                            std::optional<std::uint64_t> max_bytes,
                            std::string& out)
    -> std::expected<void, std::string>
{
  std::vector<char> chunk(1U << 20U);
  std::uint64_t total = 0;
  for (;;) {
    const auto n = ::read(fd, chunk.data(), chunk.size());
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return std::unexpected(std::format(
          "{}: read failed: {}", path.string(), std::strerror(errno)));
    }
    if (n == 0) {
      return {};
    }
    total += static_cast<std::uint64_t>(n);
    if (max_bytes && total > *max_bytes) {
      return std::unexpected(cap_error(path, *max_bytes));
    }
    out.append(chunk.data(), static_cast<std::size_t>(n));
  }
}

/// gzip: zlib inflate with auto window (gzip / zlib members), resetting at
/// each member end so concatenated members decode in sequence.
[[nodiscard]] auto decode_gzip(const std::filesystem::path& path,
                               std::string_view compressed,
                               std::optional<std::uint64_t> max_bytes)
    -> std::expected<std::string, std::string>
{
  z_stream zs {};
  constexpr int kAutoWindow = 15 + 32;
  if (inflateInit2(&zs, kAutoWindow) != Z_OK) {
    return std::unexpected(std::string {"gzip: inflateInit2 failed"});
  }
  const std::unique_ptr<z_stream, decltype(&inflateEnd)> guard {&zs,
                                                                &inflateEnd};
  std::string out;
  std::vector<char> buf(1U << 20U);
  // zlib's API takes a non-const input pointer; inflate never writes
  // through next_in.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-pro-type-const-cast)
  zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(compressed.data()));
  zs.avail_in = static_cast<uInt>(compressed.size());
  std::uint64_t total = 0;
  for (;;) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    zs.next_out = reinterpret_cast<Bytef*>(buf.data());
    zs.avail_out = static_cast<uInt>(buf.size());
    const int rc = inflate(&zs, Z_NO_FLUSH);
    const auto produced = static_cast<std::uint64_t>(buf.size() - zs.avail_out);
    total += produced;
    if (max_bytes && total > *max_bytes) {
      return std::unexpected(cap_error(path, *max_bytes));
    }
    out.append(buf.data(), static_cast<std::size_t>(produced));
    if (rc == Z_STREAM_END) {
      if (zs.avail_in == 0) {
        return out;
      }
      if (inflateReset(&zs) != Z_OK) {
        return std::unexpected(std::string {"gzip: inflateReset failed"});
      }
      continue;
    }
    if (rc != Z_OK && rc != Z_BUF_ERROR) {
      return std::unexpected(std::format(
          "gzip: {}", zs.msg != nullptr ? zs.msg : "inflate failed"));
    }
    if (rc == Z_BUF_ERROR && zs.avail_in == 0) {
      return std::unexpected(std::string {"gzip: truncated stream"});
    }
  }
}

/// zstd: ZSTD_decompressStream over the compressed bytes.
[[nodiscard]] auto decode_zstd(const std::filesystem::path& path,
                               std::string_view compressed,
                               std::optional<std::uint64_t> max_bytes)
    -> std::expected<std::string, std::string>
{
  const std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> dctx {
      ZSTD_createDCtx(), &ZSTD_freeDCtx};
  if (!dctx) {
    return std::unexpected(std::string {"zstd: cannot allocate a context"});
  }
  std::string out;
  std::vector<char> buf(1U << 20U);
  ZSTD_inBuffer in {
      .src = compressed.data(), .size = compressed.size(), .pos = 0};
  std::uint64_t total = 0;
  while (in.pos < in.size) {
    ZSTD_outBuffer ob {.dst = buf.data(), .size = buf.size(), .pos = 0};
    const auto rem = ZSTD_decompressStream(dctx.get(), &ob, &in);
    if (ZSTD_isError(rem) != 0U) {
      return std::unexpected(std::format("zstd: {}", ZSTD_getErrorName(rem)));
    }
    total += static_cast<std::uint64_t>(ob.pos);
    if (max_bytes && total > *max_bytes) {
      return std::unexpected(cap_error(path, *max_bytes));
    }
    out.append(buf.data(), static_cast<std::size_t>(ob.pos));
    if (rem == 0) {
      // A frame ended; continue with the next concatenated frame.
      ZSTD_DCtx_reset(dctx.get(), ZSTD_reset_session_only);
    }
  }
  return out;
}

}  // namespace

std::expected<std::string, std::string> read_text_file(
    const std::filesystem::path& path, std::optional<std::uint64_t> max_bytes)
{
  auto fd = sandbox_open_fd(path.string(), O_RDONLY, SandboxAccess::read);
  if (!fd) {
    return std::unexpected(std::format("{}: {}", path.string(), fd.error()));
  }
  const TextInputFd closer {*fd};
  const auto ext = path.extension().string();
  if (ext != ".gz" && ext != ".zst") {
    std::string text;
    if (auto ok = read_all(path, *fd, max_bytes, text); !ok) {
      return std::unexpected(std::move(ok.error()));
    }
    return text;
  }
  // The raw (still compressed) bytes: bounded by a generous multiple of
  // the decompressed cap so a bomb cannot exhaust memory either.
  const auto raw_cap = max_bytes.has_value()
      ? std::optional<std::uint64_t> {(*max_bytes / 2)
                                      + (std::uint64_t {64} * 1024U * 1024U)}
      : std::nullopt;
  std::string compressed;
  if (auto ok = read_all(path, *fd, raw_cap, compressed); !ok) {
    return std::unexpected(std::move(ok.error()));
  }
  if (ext == ".gz") {
    return decode_gzip(path, compressed, max_bytes);
  }
  return decode_zstd(path, compressed, max_bytes);
}

#endif  // GTOPT_USE_ARROW

}  // namespace gtopt
