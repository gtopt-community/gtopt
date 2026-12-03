/**
 * @file      fuzz_common.hpp
 * @brief     Shared helpers of the libFuzzer targets (fuzz/README.md)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>

#include <spdlog/spdlog.h>
#include <unistd.h>

namespace gtopt::fuzz
{

/// The fuzz input as text (may hold NULs and invalid UTF-8).
[[nodiscard]] inline std::string_view as_text(const std::uint8_t* data,
                                              std::size_t size) noexcept
{
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  return {reinterpret_cast<const char*>(data), size};
}

/// A private scratch directory (mkdtemp under $TMPDIR), one per process.
[[nodiscard]] inline const std::filesystem::path& scratch_dir()
{
  static const std::filesystem::path dir = []
  {
    auto templ =
        (std::filesystem::temp_directory_path() / "gtopt_fuzz_XXXXXX").string();
    if (::mkdtemp(templ.data()) == nullptr) {
      std::abort();
    }
    return std::filesystem::path {templ};
  }();
  return dir;
}

/// Write the input to `<scratch>/<name>` and return that path.
[[nodiscard]] inline std::filesystem::path write_input(std::string_view name,
                                                       const std::uint8_t* data,
                                                       std::size_t size)
{
  auto path = scratch_dir() / std::string {name};
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(as_text(data, size).data(), static_cast<std::streamsize>(size));
  return path;
}

/// Silence logging: the targets feed garbage and every warning would be
/// printed millions of times.
inline void quiet_logging()
{
  spdlog::set_level(spdlog::level::off);
}

}  // namespace gtopt::fuzz
