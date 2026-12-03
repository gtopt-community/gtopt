/**
 * @file      minisign.hpp
 * @brief     Verification of minisign-compatible Ed25519 signatures
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Reader and verifier for the file formats of the stock `minisign` tool
 * (https://jedisct1.github.io/minisign/), so an approver signs a policy
 * with `minisign -S` and gtopt / an auditor verifies it.  Verification
 * only: gtopt never handles a secret key.  The cryptography is libsodium
 * (`crypto_sign_verify_detached`, Ed25519; `crypto_generichash`,
 * BLAKE2b-512 for the pre-hashed `ED` algorithm).
 *
 * Public key file (`minisign -G`):
 *
 *     untrusted comment: minisign public key <KEYID>
 *     base64( "Ed" || key_id[8] || ed25519_pk[32] )
 *
 * Signature file (`minisign -S`, default `<file>.minisig`):
 *
 *     untrusted comment: <text>
 *     base64( alg[2] || key_id[8] || signature[64] )
 *     trusted comment: <text>
 *     base64( global_signature[64] )
 *
 * Signing (`sign_minisign`) exists only for the opt-in output certificate
 * (`integrity_options.output_cert`, key `output_sign_key`): it reads an
 * UNENCRYPTED minisign secret key (`gtopt-cuts keygen`); policies, case
 * credentials and cut files are still only verified by gtopt.
 *
 * `alg` = `ED` (minisign >= 0.8 default): `signature` signs
 * BLAKE2b-512(message); `Ed` (legacy, `minisign -l`): `signature` signs the
 * message itself.  `global_signature` signs `signature || trusted comment`,
 * so the trusted comment cannot be changed without the secret key.
 */

#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace gtopt
{

/// One minisign public key.
struct MinisignPublicKey
{
  std::array<std::uint8_t, 8> key_id {};
  std::array<std::uint8_t, 32> public_key {};

  /// Key id as minisign prints it (16 upper-case hex digits of the
  /// little-endian 64-bit id).
  [[nodiscard]] std::string key_id_hex() const;

  /// The base64 key line of a minisign `.pub` file
  /// (`Ed` | key id | public key), as `parse_minisign_public_keys` reads it.
  [[nodiscard]] std::string base64() const;

  [[nodiscard]] bool operator==(const MinisignPublicKey&) const = default;
};

/// A parsed `.minisig` file.
struct MinisignSignature
{
  std::array<std::uint8_t, 2> algorithm {};  ///< `Ed` or `ED`
  std::array<std::uint8_t, 8> key_id {};
  std::array<std::uint8_t, 64> signature {};
  std::string untrusted_comment {};
  std::string trusted_comment {};
  std::array<std::uint8_t, 64> global_signature {};

  [[nodiscard]] std::string key_id_hex() const;
  /// True for `ED` (BLAKE2b-512 pre-hashed message).
  [[nodiscard]] bool prehashed() const noexcept;
};

/// What a successful verification established.
struct MinisignVerified
{
  std::string key_id {};  ///< minisign key id of the signing key
  std::string trusted_comment {};
  std::string algorithm {};  ///< "ED" or "Ed"
};

/// Key id bytes as minisign prints them (little-endian, upper-case hex).
[[nodiscard]] std::string minisign_key_id_hex(
    const std::array<std::uint8_t, 8>& key_id);

/// Parse every public key of a minisign public key text: lines starting
/// with `untrusted comment:` and blank lines are skipped, every other line
/// must be a base64 key.  Several keys (rotation) are allowed; none is an
/// error.
[[nodiscard]] std::expected<std::vector<MinisignPublicKey>, std::string>
parse_minisign_public_keys(std::string_view text);

/// Parse a `.minisig` signature file.
[[nodiscard]] std::expected<MinisignSignature, std::string>
parse_minisign_signature(std::string_view text);

/// Verify @p message against @p signature with the key of @p trusted whose
/// key id matches the signature.  Checks the signature and the global
/// signature over the trusted comment; any failure is an error naming the
/// reason (unknown key id, bad signature, bad trusted comment).
[[nodiscard]] std::expected<MinisignVerified, std::string> verify_minisign(
    std::string_view message,
    const MinisignSignature& signature,
    const std::vector<MinisignPublicKey>& trusted);

/// An unencrypted minisign secret key (Ed25519, 64-byte libsodium form).
struct MinisignSecretKey
{
  std::array<std::uint8_t, 8> key_id {};
  std::array<std::uint8_t, 64> secret_key {};

  MinisignSecretKey() = default;
  MinisignSecretKey(const MinisignSecretKey&) = default;
  MinisignSecretKey(MinisignSecretKey&&) = default;
  MinisignSecretKey& operator=(const MinisignSecretKey&) = default;
  MinisignSecretKey& operator=(MinisignSecretKey&&) = default;
  /// Wipes the key material: every copy (an `std::expected` / optional
  /// holding one included) is zeroed when it dies.
  ~MinisignSecretKey();

  [[nodiscard]] std::string key_id_hex() const;
  /// `minisign -G`-style public key text of this key.
  [[nodiscard]] std::string public_key_text() const;
  /// Zero the secret key material (libsodium `sodium_memzero`).
  void wipe() noexcept;
};

/// Parse an UNENCRYPTED minisign secret key (`gtopt-cuts keygen`); an
/// encrypted key or a bad checksum is an error.
[[nodiscard]] std::expected<MinisignSecretKey, std::string>
parse_minisign_secret_key(std::string_view text);

/// `minisign -S` signature text (prehashed `ED`) of @p message with the
/// given trusted comment.
[[nodiscard]] std::expected<std::string, std::string> sign_minisign(
    std::string_view message,
    const MinisignSecretKey& key,
    std::string_view trusted_comment);

}  // namespace gtopt
