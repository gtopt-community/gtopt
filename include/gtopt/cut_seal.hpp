/**
 * @file      cut_seal.hpp
 * @brief     Sealed cascade hand-off cut files: per-run ephemeral HMAC key,
 *            run-id guard and atomic private writes (part 2)
 * @date      2026-11-30
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Between cascade levels the optimality cuts travel in an internal
 * Parquet file.  A `CutSealKey` is created when the cascade starts: 32
 * random bytes kept in memory only (wiped on destruction) and a random
 * run id.  The writer stores in the key-value metadata
 *
 *   gtopt.cut_seal.run_id   the run id
 *   gtopt.cut_seal.digest   SHA-256 over the rows (`seal_digest_prefix`
 *                           + one canonical line per cut, the
 *                           `gtopt.cut_chain` row form)
 *   gtopt.cut_seal.count    number of rows
 *   gtopt.cut_seal.hmac     HMAC-SHA256(key, seal_message(...)), hex
 *
 * and the next level recomputes the digest and checks the run id and the
 * HMAC before installing a single cut.  That is the `rows` digest kind
 * (`integrity_options.cascade_cut_seal_digest = rows`): it hashes the
 * decoded rows, so it survives a re-encoding of the file (the same text
 * form as `gtopt.cut_chain` / `gtopt-cuts convert`), but it formats one
 * text line per cut and costs seconds on a large cut set.
 *
 * The default `file` kind seals the exact bytes instead: a keyed BLAKE2b
 * (libsodium `crypto_generichash`, 32-byte output) over the whole file,
 * streamed in chunks.  A whole-file digest cannot live inside the file,
 * so it travels in a 0600 SIDECAR `<file>.seal` next to it (written with
 * the same `atomic_private_write`, in the cascade's private 0700 temp
 * dir), as text lines:
 *
 *   gtopt-cut-seal-v2
 *   kind=file-blake2b256
 *   run_id=<run id>
 *   size=<bytes of the sealed file>
 *   mac=<64 hex digits>
 *
 * `mac` = BLAKE2b-256 keyed with a subkey derived from the run key
 * (`crypto_kdf_derive_from_key`, context `gtcutsl2`, so the HMAC key and
 * the file-MAC key are never the same bytes) over
 * `gtopt-cut-seal-file-v1` NUL run_id NUL kind NUL <file bytes>
 * <size as 8 little-endian bytes>.  The run id and the kind are inside
 * the MAC, so an edited sidecar fails like an edited file.  The digest
 * kind is recorded with the digest: a loader refuses a sidecar whose
 * kind is unknown or is not the kind its run seals with.  The sidecar
 * is the least new surface: the key, the run-id guard and the atomic
 * private write are the existing ones, and the loader reads the file
 * ONCE into memory, checks the MAC over those bytes and parses the same
 * bytes (no window between check and parse).  The scheme is
 * format-agnostic: a text (CSV) cut file is sealed and verified with the
 * same two calls (`sealed_private_write`, `verify_file_seal`).
 *
 * See docs/cut-auditing.md, "Cascade hand-off files".
 */

#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <gtopt/enum_option.hpp>

namespace gtopt
{

inline constexpr std::string_view kv_seal_run_id = "gtopt.cut_seal.run_id";
inline constexpr std::string_view kv_seal_digest = "gtopt.cut_seal.digest";
inline constexpr std::string_view kv_seal_count = "gtopt.cut_seal.count";
inline constexpr std::string_view kv_seal_hmac = "gtopt.cut_seal.hmac";
/// First bytes hashed into `gtopt.cut_seal.digest`.
inline constexpr std::string_view seal_digest_prefix = "gtopt-cut-seal-v1\n";

/// First line of a `<file>.seal` sidecar.
inline constexpr std::string_view seal_sidecar_header = "gtopt-cut-seal-v2";
/// Suffix of the sidecar that carries a `file` seal.
inline constexpr std::string_view seal_sidecar_suffix = ".seal";
/// Domain separation of the `file` MAC input.
inline constexpr std::string_view seal_file_mac_domain =
    "gtopt-cut-seal-file-v1";

/**
 * @brief Digest kind of the cascade cut seal
 *        (`integrity_options.cascade_cut_seal_digest`).
 *
 * - `file`: keyed BLAKE2b over the exact file bytes, in a 0600
 *           `<file>.seal` sidecar; verified before parsing.  Default.
 * - `rows`: SHA-256 over one canonical text line per cut + HMAC, in the
 *           Parquet key-value metadata (survives a re-encoding; slow).
 */
enum class CutSealDigest : std::uint8_t
{
  file = 0,  ///< Keyed BLAKE2b of the file bytes (sidecar)
  rows = 1,  ///< SHA-256 of the canonical rows + HMAC (metadata)
};

inline constexpr auto cut_seal_digest_entries =
    std::to_array<EnumEntry<CutSealDigest>>({
        {.name = "file", .value = CutSealDigest::file},
        {.name = "rows", .value = CutSealDigest::rows},
    });

[[nodiscard]] constexpr auto enum_entries(CutSealDigest /*tag*/) noexcept
{
  return std::span {cut_seal_digest_entries};
}

/// The kind tag recorded with a digest (`kind=` of the sidecar):
/// `file-blake2b256` or `rows-sha256`.
[[nodiscard]] constexpr std::string_view seal_kind_tag(
    CutSealDigest digest) noexcept
{
  return digest == CutSealDigest::rows ? "rows-sha256" : "file-blake2b256";
}

/// Per-run ephemeral HMAC key + run id.  Move-only; the key bytes are
/// wiped on destruction and never written anywhere.
class CutSealKey
{
public:
  /// A fresh random key and run id (libsodium `randombytes_buf`) that
  /// seals with digest kind @p digest.
  [[nodiscard]] static CutSealKey generate(
      CutSealDigest digest = CutSealDigest::file);

  /// A key from explicit bytes (tests only).
  CutSealKey(const std::array<std::uint8_t, 32>& key,
             std::string run_id,
             CutSealDigest digest = CutSealDigest::file);

  CutSealKey(CutSealKey&& other) noexcept;
  auto operator=(CutSealKey&& other) noexcept -> CutSealKey&;
  CutSealKey(const CutSealKey&) = delete;
  auto operator=(const CutSealKey&) -> CutSealKey& = delete;
  ~CutSealKey();

  [[nodiscard]] const std::string& run_id() const noexcept { return m_run_id_; }

  /// The digest kind this run seals (and expects) its files with.
  [[nodiscard]] CutSealDigest digest() const noexcept { return m_digest_; }

  /// HMAC-SHA256 of @p message, 64 lowercase hex characters.
  [[nodiscard]] std::string hmac_hex(std::string_view message) const;

  /// Constant-time check of a hex HMAC of @p message.
  [[nodiscard]] bool verify(std::string_view message,
                            std::string_view hmac_hex) const;

  /// `file` MAC (64 hex digits) of @p bytes bound to this run id and
  /// @p kind_tag (see the file comment for the exact input).
  [[nodiscard]] std::string file_mac_hex(std::span<const std::uint8_t> bytes,
                                         std::string_view kind_tag) const;

  /// `file` MAC of the file @p path, streamed in chunks (O_NOFOLLOW;
  /// a regular file only).  Returns the MAC and the size in bytes.
  [[nodiscard]] auto file_mac_hex(const std::filesystem::path& path,
                                  std::string_view kind_tag) const
      -> std::expected<std::pair<std::string, std::uint64_t>, std::string>;

private:
  CutSealKey() = default;
  /// The file-MAC subkey (KDF of the run key), wiped by the caller.
  [[nodiscard]] std::array<std::uint8_t, 32> file_mac_subkey() const;
  std::array<std::uint8_t, 32> m_key_ {};
  std::string m_run_id_;
  CutSealDigest m_digest_ {CutSealDigest::file};
};

/// Parsed `<file>.seal` sidecar (`file` digest kind).
struct CutSealSidecar
{
  std::string kind;
  std::string run_id;
  std::uint64_t size {0};
  std::string mac;
};

/// `<path>.seal`.
[[nodiscard]] std::filesystem::path seal_sidecar_path(
    const std::filesystem::path& path);

/// Read and parse the sidecar of @p path: nullopt when there is none, an
/// error for a malformed, oversized, symlinked or non-regular sidecar.
[[nodiscard]] auto read_seal_sidecar(const std::filesystem::path& path)
    -> std::expected<std::optional<CutSealSidecar>, std::string>;

/// Check the `file` seal of @p path whose exact bytes are @p bytes (the
/// caller read them once and parses the same buffer afterwards): the
/// sidecar must exist, record the kind @p key seals with (an unknown or
/// another kind is refused), carry this run's id, the size of @p bytes
/// and the MAC of @p bytes under @p key.  Errors name the failed check.
[[nodiscard]] std::expected<void, std::string> verify_file_seal(
    const std::filesystem::path& path,
    std::span<const std::uint8_t> bytes,
    const CutSealKey& key);

/// Same, streaming the file @p path from disk in chunks (text cut files
/// and other consumers that do not keep the bytes).
[[nodiscard]] std::expected<void, std::string> verify_file_seal(
    const std::filesystem::path& path, const CutSealKey& key);

/// The authenticated message:
/// `gtopt-cut-seal-v1` NUL run_id NUL digest NUL count.
[[nodiscard]] std::string seal_message(std::string_view run_id,
                                       std::string_view digest,
                                       std::uint64_t count);

/// Write @p final_path atomically and privately: @p writer fills a fresh
/// mode-0600 temporary (`with_atomic_file`, atomic_file.hpp) in the same
/// directory, which is then fsync'ed and renamed over @p final_path (and
/// the directory fsync'ed).
/// A symlink at @p final_path is refused.  On any failure the temporary
/// is removed and @p final_path is left untouched.
[[nodiscard]] std::expected<void, std::string> atomic_private_write(
    const std::filesystem::path& final_path,
    const std::function<std::expected<void, std::string>(
        const std::filesystem::path& tmp)>& writer);

/// `atomic_private_write` + seal.  For a `file` key the MAC is computed
/// over the private temporary right after @p writer filled it (before
/// the rename makes it visible), and the `<final_path>.seal` sidecar is
/// then written atomically (0600) too; a stale sidecar of an earlier
/// write is removed first, and a failed sidecar write removes the data
/// file.  For a `rows` key this is `atomic_private_write` alone (the
/// writer embeds the `gtopt.cut_seal.*` metadata itself).
[[nodiscard]] std::expected<void, std::string> sealed_private_write(
    const std::filesystem::path& final_path,
    const CutSealKey& key,
    const std::function<std::expected<void, std::string>(
        const std::filesystem::path& tmp)>& writer);

}  // namespace gtopt
