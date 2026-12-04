/**
 * @file      sha256.hpp
 * @brief     FIPS 180-4 SHA-256 (self-contained, no OpenSSL dependency)
 * @date      2026-11-25
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One implementation shared by the LP fingerprint (lp_fingerprint.cpp),
 * the solver-library identity check (plugin_integrity.cpp) and the run
 * manifest (run_manifest.cpp).  The result equals `sha256sum`, Python's
 * hashlib.sha256 and CMake's file(SHA256).
 *
 * `Sha256` is the incremental form (feed bytes with `update`, read the
 * digest with `hex_digest`); `sha256_hex` hashes one buffer and
 * `sha256_file_hex` streams a file in fixed-size chunks, so hashing a
 * multi-GB input never holds it in memory.
 *
 * Two block-compression backends (option GTOPT_SHA256_SHANI, default
 * ON): `shani`, the x86 SHA extensions (SHA-NI), picked at run time when
 * the CPU has them; and `portable`, plain C++ (the only one when the
 * option is OFF, on other CPUs, or with GTOPT_SHA256_BACKEND=portable in
 * the environment).  Both give the same digest.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace gtopt
{

/// Incremental SHA-256.  Not thread-safe; one instance per stream.
class Sha256
{
public:
  /// Append @p data to the message.
  void update(std::span<const std::byte> data) noexcept;
  /// Append the bytes of @p data to the message.
  void update(std::string_view data) noexcept;

  /// Finish the message and return the digest as 64 lowercase hex
  /// characters.  The instance is reset afterwards (ready for a new
  /// message).
  [[nodiscard]] std::string hex_digest();

  /// Total number of bytes fed so far.
  [[nodiscard]] constexpr std::uint64_t size() const noexcept
  {
    return m_total_;
  }

private:
  /// Compress whole 64-byte blocks (`blocks.size()` a multiple of 64).
  void process_blocks(std::span<const std::byte> blocks) noexcept;

  static constexpr std::array<std::uint32_t, 8> k_init_ {
      0x6a09e667,
      0xbb67ae85,
      0x3c6ef372,
      0xa54ff53a,
      0x510e527f,
      0x9b05688c,
      0x1f83d9ab,
      0x5be0cd19,
  };

  std::array<std::uint32_t, 8> m_h_ {k_init_};
  std::array<std::byte, 64> m_buf_ {};
  std::size_t m_buf_len_ {0};
  std::uint64_t m_total_ {0};
};

/// SHA-256 of @p data as 64 lowercase hex characters.
[[nodiscard]] std::string sha256_hex(std::span<const std::byte> data);

/// SHA-256 of the bytes of @p data as 64 lowercase hex characters.
[[nodiscard]] std::string sha256_hex(std::string_view data);

/// SHA-256 of the file at @p path, read in 1 MiB chunks.  Returns
/// `std::nullopt` when the file cannot be opened or read.
[[nodiscard]] std::optional<std::string> sha256_file_hex(
    const std::filesystem::path& path);

/// Name of the block-compression backend in use: "shani" or "portable".
[[nodiscard]] std::string_view sha256_backend() noexcept;

namespace detail
{
/// SHA-256 block-compression backends (see the file comment).
enum class Sha256Backend : std::uint8_t
{
  portable,
  shani,
};

/// True when @p backend is compiled in and this CPU can run it.
[[nodiscard]] bool sha256_backend_available(Sha256Backend backend) noexcept;

/// Compress the 64-byte blocks of @p blocks (size a multiple of 64) into
/// @p state with @p backend, which must be available.  For tests that
/// compare the backends; normal callers use Sha256.
void sha256_compress(Sha256Backend backend,
                     std::array<std::uint32_t, 8>& state,
                     std::span<const std::byte> blocks) noexcept;
}  // namespace detail

}  // namespace gtopt
