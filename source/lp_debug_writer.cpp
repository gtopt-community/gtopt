/**
 * @file      lp_debug_writer.cpp
 * @brief     Implementation of LpDebugWriter
 * @date      2026-05-01
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <utility>

#include <gtopt/file_io.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_debug_writer.hpp>

#if GTOPT_PLATFORM_POSIX
#  include <fcntl.h>  // O_RDONLY, O_WRONLY
#  include <spawn.h>  // posix_spawn
#  include <sys/wait.h>  // waitpid
#  include <unistd.h>  // STDIN_FILENO
#endif

namespace gtopt
{

namespace
{

/// Compress @p src_path into `<src_path><ext>` with @p codec through the
/// file layer, then remove the source.  Empty on failure (source kept).
[[nodiscard]] std::string lp_compress_inline(const std::string& src_path,
                                             fio::FileCodec codec)
{
  auto dst = src_path + std::string {fio::codec_extension(codec)};
  if (auto c = fio::compress_file_atomic(src_path, dst, codec); !c) {
    SPDLOG_WARN("LpDebugWriter: cannot compress {}, the source is kept: {}",
                src_path,
                c.error().message());
    return {};
  }
  if (auto r = fio::remove_file(src_path); !r) {
    SPDLOG_WARN("LpDebugWriter: {}", r.error().message());
  }
  return dst;
}

}  // namespace

std::string gzip_lp_file_inline(const std::string& src_path)
{
  return lp_compress_inline(src_path, fio::FileCodec::gzip);
}

std::string zstd_lp_file_inline(const std::string& src_path)
{
  return lp_compress_inline(src_path, fio::FileCodec::zstd);
}

std::string compress_lp_file(const std::string& src_path,
                             const std::string& lp_compression)
{
  const auto codec = fio::codec_from_name(lp_compression);
  if (codec == fio::FileCodec::none) {
    return src_path;
  }
  const auto out = lp_compress_inline(src_path, codec);
  return out.empty() ? src_path : out;
}

LpDebugWriter::LpDebugWriter(std::string directory,
                             const std::string& compression)
    : m_directory_(std::move(directory))
    , m_codec_(fio::codec_from_name(compression))
{
}

bool LpDebugWriter::is_active() const noexcept
{
  return !m_directory_.empty();
}

std::expected<std::string, Error> LpDebugWriter::write(
    const LinearInterface& li, const std::string& filepath_stem) const
{
  if (!is_active()) {
    return std::string {};
  }
  // Never throw from a diagnostic dump: an unwritable directory only
  // makes this dump fail with a warning.  `ensure_dir` is idempotent and
  // thread-safe (concurrent aperture tasks).
  if (auto d =
          fio::ensure_dir(std::filesystem::path(filepath_stem).parent_path());
      !d)
  {
    SPDLOG_WARN("LpDebugWriter: {}", d.error().message());
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message = d.error().message(),
        .status = d.error().errnum,
    });
  }
  auto result = li.write_lp(filepath_stem,
                            LpFileFormat::lp,
                            LpFormatFallback::other_format,
                            m_codec_);
  if (!result) {
    SPDLOG_WARN("{}", result.error().message);
    return result;
  }
  SPDLOG_DEBUG("LpDebugWriter: saved LP to {}", *result);
  return result;
}

namespace
{

/// Case-insensitive equality of one trimmed token against `wanted`.
[[nodiscard]] constexpr bool tok_eq_ci(std::string_view tok,
                                       std::string_view wanted) noexcept
{
  if (tok.size() != wanted.size()) {
    return false;
  }
  for (std::size_t i = 0; i < tok.size(); ++i) {
    const auto a = static_cast<unsigned char>(tok[i]);
    const auto b = static_cast<unsigned char>(wanted[i]);
    const auto al =
        (a >= 'A' && a <= 'Z') ? static_cast<unsigned char>(a + 32U) : a;
    const auto bl =
        (b >= 'A' && b <= 'Z') ? static_cast<unsigned char>(b + 32U) : b;
    if (al != bl) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] constexpr std::string_view trim_ws(std::string_view s) noexcept
{
  while (!s.empty()
         && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r'
             || s.front() == '\n'))
  {
    s.remove_prefix(1);
  }
  while (!s.empty()
         && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'
             || s.back() == '\n'))
  {
    s.remove_suffix(1);
  }
  return s;
}

[[nodiscard]] std::string_view pass_token(LpDebugPass which) noexcept
{
  switch (which) {
    case LpDebugPass::forward:
      return "forward";
    case LpDebugPass::backward:
      return "backward";
    case LpDebugPass::aperture:
      return "aperture";
  }
  return "";
}

}  // namespace

bool lp_debug_passes_includes(std::string_view passes,
                              LpDebugPass which) noexcept
{
  // Empty / unset → legacy default "forward,aperture" (backward NOT included)
  if (trim_ws(passes).empty()) {
    return which == LpDebugPass::forward || which == LpDebugPass::aperture;
  }
  const auto wanted = pass_token(which);
  std::string_view rest = passes;
  while (!rest.empty()) {
    const auto comma = rest.find(',');
    const auto raw =
        (comma == std::string_view::npos) ? rest : rest.substr(0, comma);
    const auto tok = trim_ws(raw);
    if (tok_eq_ci(tok, "all")) {
      return true;
    }
    if (tok_eq_ci(tok, wanted)) {
      return true;
    }
    if (comma == std::string_view::npos) {
      break;
    }
    rest.remove_prefix(comma + 1);
  }
  return false;
}

}  // namespace gtopt
