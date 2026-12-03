// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      minisign_test_helpers.hpp
 * @brief     TEST ONLY: throw-away Ed25519 keys and minisign signatures
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * gtopt itself never signs; these helpers produce minisign-format keys and
 * signatures with libsodium so the verifier can be tested on many
 * variants (wrong key, tampered file, tampered trusted comment).  Every
 * key is generated in memory per test and never written outside the test
 * scratch directory.
 */

#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/minisign.hpp>
#include <sodium.h>

namespace gtopt::test
{

struct MsTestKey
{
  std::array<std::uint8_t, 8> key_id {};
  std::array<unsigned char, crypto_sign_PUBLICKEYBYTES> pk {};
  std::array<unsigned char, crypto_sign_SECRETKEYBYTES> sk {};
};

[[nodiscard]] inline MsTestKey ms_make_key()
{
  if (::sodium_init() < 0) {
    return {};
  }
  MsTestKey k;
  ::crypto_sign_keypair(k.pk.data(), k.sk.data());
  ::randombytes_buf(k.key_id.data(), k.key_id.size());
  return k;
}

[[nodiscard]] inline std::string ms_b64(std::span<const unsigned char> bin)
{
  std::string out(
      sodium_base64_ENCODED_LEN(bin.size(), sodium_base64_VARIANT_ORIGINAL),
      '\0');
  ::sodium_bin2base64(out.data(),
                      out.size(),
                      bin.data(),
                      bin.size(),
                      sodium_base64_VARIANT_ORIGINAL);
  out.resize(out.find('\0'));
  return out;
}

/// `minisign -G` public key file text.
[[nodiscard]] inline std::string ms_public_key_text(const MsTestKey& k)
{
  std::vector<unsigned char> raw {'E', 'd'};
  raw.insert(raw.end(), k.key_id.begin(), k.key_id.end());
  raw.insert(raw.end(), k.pk.begin(), k.pk.end());
  return "untrusted comment: minisign public key "
      + minisign_key_id_hex(k.key_id) + "\n" + ms_b64(raw) + "\n";
}

/// `minisign -S` signature file text (prehashed `ED` unless @p legacy).
[[nodiscard]] inline std::string ms_sign(
    std::string_view message,
    const MsTestKey& k,
    std::string_view trusted_comment = "timestamp:0\tfile:test",
    bool legacy = false)
{
  std::array<unsigned char, crypto_sign_BYTES> sig {};
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  const auto* msg = reinterpret_cast<const unsigned char*>(message.data());
  if (legacy) {
    ::crypto_sign_detached(
        sig.data(), nullptr, msg, message.size(), k.sk.data());
  } else {
    std::array<unsigned char, crypto_generichash_BYTES_MAX> h {};
    ::crypto_generichash(h.data(), h.size(), msg, message.size(), nullptr, 0);
    ::crypto_sign_detached(
        sig.data(), nullptr, h.data(), h.size(), k.sk.data());
  }
  std::vector<unsigned char> line2 {
      'E', static_cast<unsigned char>(legacy ? 'd' : 'D')};
  line2.insert(line2.end(), k.key_id.begin(), k.key_id.end());
  line2.insert(line2.end(), sig.begin(), sig.end());

  std::vector<unsigned char> global_msg(sig.begin(), sig.end());
  global_msg.insert(
      global_msg.end(), trusted_comment.begin(), trusted_comment.end());
  std::array<unsigned char, crypto_sign_BYTES> global {};
  ::crypto_sign_detached(global.data(),
                         nullptr,
                         global_msg.data(),
                         global_msg.size(),
                         k.sk.data());
  return "untrusted comment: signature from minisign secret key\n"
      + ms_b64(line2) + "\ntrusted comment: " + std::string {trusted_comment}
  + "\n" + ms_b64(global) + "\n";
}

}  // namespace gtopt::test
