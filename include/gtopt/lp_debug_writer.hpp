/**
 * @file      lp_debug_writer.hpp
 * @brief     LpDebugWriter – LP debug dumps through the file layer
 * @date      2026-05-01
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <expected>
#include <string>

#include <gtopt/basic_types.hpp>
#include <gtopt/error.hpp>
#include <gtopt/file_io.hpp>

namespace gtopt
{

class LinearInterface;

/// Check whether a (scene_uid, phase_uid) pair falls inside the optional
/// debug filter ranges.  Empty optionals mean "no bound on that side".
[[nodiscard]] constexpr bool in_lp_debug_range(int scene_uid,
                                               int phase_uid,
                                               OptInt scene_min,
                                               OptInt scene_max,
                                               OptInt phase_min,
                                               OptInt phase_max) noexcept
{
  return (!scene_min || scene_uid >= *scene_min)
      && (!scene_max || scene_uid <= *scene_max)
      && (!phase_min || phase_uid >= *phase_min)
      && (!phase_max || phase_uid <= *phase_max);
}

/// SDDP passes enumerated for `lp_debug_passes` membership tests.
/// Kept as a tiny enum (string-tag pairs lower in the .cpp) rather than
/// a bit-flag so call sites stay readable: `lp_debug_passes_includes(s,
/// LpDebugPass::backward)`.
enum class LpDebugPass : std::uint8_t
{
  forward,
  backward,
  aperture,
};

/// Return true iff @p passes (a comma-separated list of pass tokens,
/// case-insensitive, whitespace-tolerant) selects @p which.  An empty
/// or unset @p passes string falls back to the legacy default
/// `"forward,aperture"`.  The literal token `"all"` matches every
/// pass.  Unknown tokens are silently skipped (the surrounding
/// configuration layer is responsible for warning the user).
[[nodiscard]] bool lp_debug_passes_includes(std::string_view passes,
                                            LpDebugPass which) noexcept;

/// @name Compression utility functions
/// Inline codecs only (libzstd, zlib) through the file layer
/// (`fio::compress_file_atomic`): the compressed file appears only
/// complete, no external program is run, and the source is removed only
/// after the compressed file was published.
/// @{

/// Compress @p src_path to `<src_path>.gz`.  Returns the .gz path, or
/// empty on failure (the source is then kept).
[[nodiscard]] std::string gzip_lp_file_inline(const std::string& src_path);

/// Compress @p src_path to `<src_path>.zst`.  Returns the .zst path, or
/// empty on failure (the source is then kept).
[[nodiscard]] std::string zstd_lp_file_inline(const std::string& src_path);

/// Compress an existing file with the codec named @p lp_compression
/// (`fio::codec_from_name`: "" / zstd / any unknown name -> zstd, gzip,
/// none / uncompressed -> no compression).  Returns the compressed path,
/// or @p src_path when nothing was compressed (codec none, or a failure,
/// logged; the source is kept).
[[nodiscard]] std::string compress_lp_file(
    const std::string& src_path, const std::string& lp_compression = {});

/// @}

/// LP debug dumps (`lp_debug`, the SDDP / monolithic per-cell dumps).
///
/// Construct with a non-empty @p directory to activate.  Every file goes
/// through `LinearInterface::write_lp`, i.e. the file layer: the solver
/// writes a registry-tracked raw temporary in @p directory, compressed
/// (codec from @p compression, `fio::codec_from_name`: default zstd) or
/// renamed atomically into the final name; the raw temporary never
/// survives.  A failed dump is logged as a warning and never throws.
/// Thread-safe: concurrent `write` calls (parallel aperture tasks) share
/// no mutable state.
class LpDebugWriter
{
public:
  LpDebugWriter() = default;
  explicit LpDebugWriter(std::string directory,
                         const std::string& compression = {});

  /// Returns true when this writer will actually write files.
  [[nodiscard]] bool is_active() const noexcept;

  /// The codec of the files written.
  [[nodiscard]] fio::FileCodec codec() const noexcept { return m_codec_; }

  /// Write the LP of @p li to `<filepath_stem>.lp<codec extension>`.
  /// Returns the path written, or the error (already logged as a
  /// warning); an inactive writer returns an empty path.
  [[nodiscard]] std::expected<std::string, Error> write(
      const LinearInterface& li, const std::string& filepath_stem) const;

private:
  std::string m_directory_ {};
  fio::FileCodec m_codec_ {fio::FileCodec::zstd};
};

}  // namespace gtopt
