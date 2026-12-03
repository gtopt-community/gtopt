/**
 * @file      sealed_file.hpp
 * @brief     Sealed (encrypted) input files: the `gtseal` v1 container
 * @date      2026-12-02
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A sealed file carries a confidential input (a ReserveMarket offer book
 * table, the operator δ file) encrypted to one or more X25519 recipient
 * keys.  The layout follows the age design (one random file key per file,
 * one stanza per recipient, an authenticated header, a chunked AEAD
 * payload) with libsodium primitives only:
 *
 * ```
 * magic "GTSEAL\0" + version 0x01            8 bytes
 * suite 0x01, flags 0x00                     2 bytes
 * role length (u16 LE) + role (UTF-8)        2 + n bytes
 * recipient count (u8, 1..16)                1 byte
 * per recipient: key id (8) + crypto_box_seal(file key) (80)
 * payload chunk size (u32 LE)                4 bytes
 * secretstream header                        24 bytes
 * header MAC = BLAKE2b-256 keyed with KDF(file key, 1, "gtsealhd")
 *              over every preceding byte     32 bytes
 * payload: crypto_secretstream_xchacha20poly1305 chunks keyed with
 *          KDF(file key, 2, "gtsealpl"), AAD = header MAC, the last one
 *          tagged FINAL, no trailing bytes.
 * ```
 *
 * The header MAC authenticates the whole header (role, recipients, chunk
 * size) and commits to the file key, so two recipients cannot be shown
 * two different plaintexts.  The key id (first 8 bytes of
 * BLAKE2b-256("gtopt-seal-keyid-v1" || public key)) is a lookup hint only:
 * a recipient is confirmed by unwrapping its stanza.  See
 * docs/security/encrypted-inputs.md.
 *
 * Secret keys and decrypted plaintext live in `sodium_malloc` memory
 * (guard pages, excluded from core dumps, zeroed on free).
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gtopt::seal
{

inline constexpr std::string_view file_suffix = ".gtseal";
inline constexpr std::size_t key_bytes = 32;
inline constexpr std::size_t key_id_bytes = 8;
inline constexpr std::size_t max_recipients = 16;
inline constexpr std::size_t max_role_bytes = 1024;
inline constexpr std::uint32_t default_chunk_size = 65536;
inline constexpr std::uint32_t min_chunk_size = 1024;
inline constexpr std::uint32_t max_chunk_size = 16U * 1024U * 1024U;
/// Largest key file read (a key file is a few lines).
inline constexpr std::size_t max_key_file_bytes = 4096;

/// Text prefixes of the key files (one base64 line each).
inline constexpr std::string_view secret_key_prefix = "gtseal-sk1:";
inline constexpr std::string_view public_key_prefix = "gtseal-pk1:";

using PublicKey = std::array<unsigned char, key_bytes>;

/// True when libsodium initialised (idempotent, thread-safe).
[[nodiscard]] bool sodium_ready() noexcept;

/// Hex key id (16 characters) of @p pk.
[[nodiscard]] std::string key_id_hex(const PublicKey& pk);

/// An X25519 secret key in locked, guarded memory (zeroed on destruction).
class SecretKey
{
public:
  SecretKey() = default;
  SecretKey(const SecretKey&) = delete;
  SecretKey& operator=(const SecretKey&) = delete;
  SecretKey(SecretKey&& other) noexcept;
  SecretKey& operator=(SecretKey&& other) noexcept;
  ~SecretKey();

  /// Copy @p bytes (exactly key_bytes) into guarded memory.
  [[nodiscard]] static std::expected<SecretKey, std::string> from_bytes(
      std::span<const unsigned char> bytes);
  /// A fresh random key (tests, keygen).
  [[nodiscard]] static SecretKey generate();

  [[nodiscard]] bool valid() const noexcept { return m_key_ != nullptr; }
  [[nodiscard]] const unsigned char* data() const noexcept { return m_key_; }
  [[nodiscard]] const PublicKey& public_key() const noexcept { return m_pk_; }
  [[nodiscard]] std::string key_id() const { return key_id_hex(m_pk_); }

private:
  unsigned char* m_key_ {nullptr};
  PublicKey m_pk_ {};
};

/// Decrypted bytes in guarded memory (excluded from core dumps, zeroed
/// when freed).
class PlainBuffer
{
public:
  explicit PlainBuffer(std::size_t size);
  PlainBuffer(const PlainBuffer&) = delete;
  PlainBuffer& operator=(const PlainBuffer&) = delete;
  PlainBuffer(PlainBuffer&&) = delete;
  PlainBuffer& operator=(PlainBuffer&&) = delete;
  ~PlainBuffer();

  [[nodiscard]] unsigned char* data() noexcept { return m_data_; }
  [[nodiscard]] const unsigned char* data() const noexcept { return m_data_; }
  [[nodiscard]] std::size_t size() const noexcept { return m_size_; }
  void shrink(std::size_t size) noexcept
  {
    if (size < m_size_) {
      m_size_ = size;
    }
  }
  [[nodiscard]] std::string_view view() const noexcept
  {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    return {reinterpret_cast<const char*>(m_data_), m_size_};
  }

private:
  unsigned char* m_data_ {nullptr};
  std::size_t m_size_ {0};
};

/// Public part of a sealed file's header (never the content).
struct SealHeader
{
  int version {0};
  std::string role {};
  std::vector<std::string> key_ids {};
  std::uint32_t chunk_size {0};
  std::size_t header_size {0};
  std::size_t payload_size {0};
};

/// True when @p bytes start with the gtseal magic.
[[nodiscard]] bool is_sealed(std::span<const unsigned char> bytes) noexcept;

/// Parse the header (no key needed, nothing verified but the layout).
[[nodiscard]] std::expected<SealHeader, std::string> inspect(
    std::span<const unsigned char> sealed);

/// Streaming encryption: the header is known up front, so a writer emits
/// it, then the ciphertext of every complete chunk as data arrives, then
/// the FINAL chunk.  No plaintext is ever written anywhere but the
/// guarded chunk buffer.
class SealWriter
{
public:
  SealWriter(const SealWriter&) = delete;
  SealWriter& operator=(const SealWriter&) = delete;
  SealWriter(SealWriter&&) noexcept;
  SealWriter& operator=(SealWriter&&) noexcept;
  ~SealWriter();

  [[nodiscard]] static std::expected<SealWriter, std::string> start(
      std::string_view role,
      std::span<const PublicKey> recipients,
      std::uint32_t chunk_size = default_chunk_size);

  /// Header bytes (write them first).
  [[nodiscard]] const std::vector<unsigned char>& header() const noexcept;
  /// Append the ciphertext of every chunk completed by @p data to @p out.
  void update(std::span<const unsigned char> data,
              std::vector<unsigned char>& out);
  /// Append the FINAL chunk to @p out; the writer is spent afterwards.
  void finish(std::vector<unsigned char>& out);
  [[nodiscard]] bool finished() const noexcept;

private:
  struct State;
  explicit SealWriter(std::unique_ptr<State> st) noexcept;
  std::unique_ptr<State> m_st_;
};

/// Encrypt @p plain for @p recipients, bound to @p role.
[[nodiscard]] std::expected<std::vector<unsigned char>, std::string> seal(
    std::span<const unsigned char> plain,
    std::string_view role,
    std::span<const PublicKey> recipients,
    std::uint32_t chunk_size = default_chunk_size);

/// Decrypt @p sealed with @p key; refuses a wrong key, a tampered header
/// or chunk, a truncated or extended payload and a role other than
/// @p expected_role.  Error messages never contain plaintext.
[[nodiscard]] std::expected<std::shared_ptr<PlainBuffer>, std::string> open(
    std::span<const unsigned char> sealed,
    std::string_view expected_role,
    const SecretKey& key);

/// Key file text of @p key / @p pk (comment line + one base64 line).
[[nodiscard]] std::string format_secret_key(const SecretKey& key);
[[nodiscard]] std::string format_public_key(const PublicKey& pk);

[[nodiscard]] std::expected<SecretKey, std::string> parse_secret_key(
    std::string_view text);
[[nodiscard]] std::expected<PublicKey, std::string> parse_public_key(
    std::string_view text);

/// Read a secret key file: no symlink, a regular file owned by the
/// effective user with no group / world permission bit (0600 / 0400).
/// The file content is zeroed after parsing.
[[nodiscard]] std::expected<SecretKey, std::string> load_secret_key_file(
    const std::filesystem::path& path);

/// Read a public key file (no symlink, regular file).
[[nodiscard]] std::expected<PublicKey, std::string> load_public_key_file(
    const std::filesystem::path& path);

/// Read a sealed file whole (no symlink, regular file, at most
/// @p max_bytes).
[[nodiscard]] std::expected<std::vector<unsigned char>, std::string>
read_sealed_file(const std::filesystem::path& path, std::size_t max_bytes);

}  // namespace gtopt::seal
