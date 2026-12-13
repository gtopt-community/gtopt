/**
 * @file      minisign.cpp
 * @brief     Verification of minisign-compatible Ed25519 signatures
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <iterator>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/minisign.hpp>
#include <gtopt/std_compat.hpp>
#include <sodium.h>

namespace gtopt
{

namespace
{

constexpr std::string_view untrusted_prefix = "untrusted comment:";
constexpr std::string_view trusted_prefix = "trusted comment: ";

[[nodiscard]] bool sodium_ready() noexcept
{
  // sodium_init() is thread-safe and idempotent: 0 = initialised now,
  // 1 = already initialised, -1 = failure.
  static const bool ok = ::sodium_init() >= 0;
  return ok;
}

/// Split @p text into lines, dropping a trailing '\r' from each.
[[nodiscard]] std::vector<std::string_view> split_lines(std::string_view text)
{
  std::vector<std::string_view> lines;
  for (auto&& part : std::views::split(text, '\n')) {
    std::string_view line {part.begin(), part.end()};
    if (line.ends_with('\r')) {
      line.remove_suffix(1);
    }
    lines.push_back(line);
  }
  // A final newline yields one empty trailing element.
  while (!lines.empty() && lines.back().empty()) {
    lines.pop_back();
  }
  return lines;
}

[[nodiscard]] std::string_view ms_trim(std::string_view s) noexcept
{
  constexpr std::string_view ws = " \t";
  const auto b = s.find_first_not_of(ws);
  if (b == std::string_view::npos) {
    return {};
  }
  const auto e = s.find_last_not_of(ws);
  return s.substr(b, e - b + 1);
}

/// Zeroes a buffer (libsodium `sodium_memzero`, never optimised away) when
/// it goes out of scope: secret material is wiped on every return path.
class SecureWipe
{
public:
  SecureWipe(void* data, std::size_t size) noexcept
      : m_data_(data)
      , m_size_(size)
  {
  }
  SecureWipe(const SecureWipe&) = delete;
  SecureWipe(SecureWipe&&) = delete;
  auto operator=(const SecureWipe&) -> SecureWipe& = delete;
  auto operator=(SecureWipe&&) -> SecureWipe& = delete;
  ~SecureWipe() { ::sodium_memzero(m_data_, m_size_); }

private:
  void* m_data_;
  std::size_t m_size_;
};

/// Decode standard base64 into exactly @p N bytes.
template<std::size_t N>
[[nodiscard]] std::optional<std::array<std::uint8_t, N>> decode_exact(
    std::string_view b64)
{
  // One spare byte detects over-long input.  The buffer may hold secret
  // key bytes: wiped on every path.
  std::array<std::uint8_t, N + 1> buf {};
  const SecureWipe wipe_buf {buf.data(), buf.size()};
  std::size_t len = 0;
  const char* end = nullptr;
  if (::sodium_base642bin(buf.data(),
                          buf.size(),
                          b64.data(),
                          b64.size(),
                          nullptr,
                          &len,
                          &end,
                          sodium_base64_VARIANT_ORIGINAL)
          != 0
      || len != N || end != b64.data() + b64.size())
  {
    return std::nullopt;
  }
  std::array<std::uint8_t, N> out {};
  std::ranges::copy(std::span {buf}.first(N), out.begin());
  return out;
}

}  // namespace

std::string minisign_key_id_hex(const std::array<std::uint8_t, 8>& key_id)
{
  std::string out;
  out.reserve(16);
  for (const auto byte : key_id | std::views::reverse) {
    std::format_to(std::back_inserter(out), "{:02X}", byte);
  }
  return out;
}

std::string MinisignPublicKey::key_id_hex() const
{
  return minisign_key_id_hex(key_id);
}

std::string MinisignSignature::key_id_hex() const
{
  return minisign_key_id_hex(key_id);
}

bool MinisignSignature::prehashed() const noexcept
{
  return algorithm[0] == 'E' && algorithm[1] == 'D';
}

std::expected<std::vector<MinisignPublicKey>, std::string>
parse_minisign_public_keys(std::string_view text)
{
  if (!sodium_ready()) {
    return std::unexpected("libsodium initialisation failed");
  }
  std::vector<MinisignPublicKey> keys;
  for (const auto [i, raw] : gtopt::compat::enumerate(split_lines(text))) {
    const auto line = ms_trim(raw);
    if (line.empty() || line.starts_with(untrusted_prefix)) {
      continue;
    }
    const auto bytes = decode_exact<42>(line);
    if (!bytes) {
      return std::unexpected(std::format(
          "line {}: not a minisign public key (base64 of 42 bytes)", i + 1));
    }
    if ((*bytes)[0] != 'E' || (*bytes)[1] != 'd') {
      return std::unexpected(
          std::format("line {}: unsupported public key algorithm", i + 1));
    }
    MinisignPublicKey key;
    std::ranges::copy(std::span {*bytes}.subspan(2, 8), key.key_id.begin());
    std::ranges::copy(std::span {*bytes}.subspan(10, 32),
                      key.public_key.begin());
    keys.push_back(key);
  }
  if (keys.empty()) {
    return std::unexpected("no minisign public key found");
  }
  return keys;
}

std::expected<MinisignSignature, std::string> parse_minisign_signature(
    std::string_view text)
{
  if (!sodium_ready()) {
    return std::unexpected("libsodium initialisation failed");
  }
  const auto lines = split_lines(text);
  if (lines.size() != 4) {
    return std::unexpected(std::format(
        "a minisign signature has 4 lines, this one has {}", lines.size()));
  }
  if (!lines[0].starts_with(untrusted_prefix)) {
    return std::unexpected(
        "line 1 must start with 'untrusted comment:' (not a minisign "
        "signature)");
  }
  if (!lines[2].starts_with(trusted_prefix)) {
    return std::unexpected("line 3 must start with 'trusted comment: '");
  }
  const auto sig = decode_exact<74>(ms_trim(lines[1]));
  if (!sig) {
    return std::unexpected("line 2: not a minisign signature (74 bytes)");
  }
  const auto global = decode_exact<64>(ms_trim(lines[3]));
  if (!global) {
    return std::unexpected("line 4: not a minisign global signature");
  }
  MinisignSignature out;
  std::ranges::copy(std::span {*sig}.first(2), out.algorithm.begin());
  if (out.algorithm[0] != 'E'
      || (out.algorithm[1] != 'D' && out.algorithm[1] != 'd'))
  {
    return std::unexpected("unsupported signature algorithm");
  }
  std::ranges::copy(std::span {*sig}.subspan(2, 8), out.key_id.begin());
  std::ranges::copy(std::span {*sig}.subspan(10, 64), out.signature.begin());
  out.untrusted_comment = ms_trim(lines[0].substr(untrusted_prefix.size()));
  out.trusted_comment = lines[2].substr(trusted_prefix.size());
  out.global_signature = *global;
  return out;
}

std::expected<MinisignVerified, std::string> verify_minisign(
    std::string_view message,
    const MinisignSignature& signature,
    const std::vector<MinisignPublicKey>& trusted)
{
  if (!sodium_ready()) {
    return std::unexpected("libsodium initialisation failed");
  }
  const auto key =
      std::ranges::find(trusted, signature.key_id, &MinisignPublicKey::key_id);
  if (key == trusted.end()) {
    std::string known;
    for (const auto& k : trusted) {
      known += known.empty() ? "" : ", ";
      known += k.key_id_hex();
    }
    return std::unexpected(
        std::format("signed by key {}, which is not a trusted key (trusted: "
                    "{})",
                    signature.key_id_hex(),
                    known.empty() ? std::string {"none"} : known));
  }

  // libsodium takes const unsigned char*; the message is a char buffer.
  // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
  const auto* msg = reinterpret_cast<const unsigned char*>(message.data());
  // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
  int rc = -1;
  if (signature.prehashed()) {
    std::array<unsigned char, crypto_generichash_BYTES_MAX> digest {};
    if (::crypto_generichash(
            digest.data(), digest.size(), msg, message.size(), nullptr, 0)
        != 0)
    {
      return std::unexpected("BLAKE2b failed");
    }
    rc = ::crypto_sign_verify_detached(signature.signature.data(),
                                       digest.data(),
                                       digest.size(),
                                       key->public_key.data());
  } else {
    rc = ::crypto_sign_verify_detached(signature.signature.data(),
                                       msg,
                                       message.size(),
                                       key->public_key.data());
  }
  if (rc != 0) {
    return std::unexpected(std::format(
        "signature verification failed (key {}): the file was changed "
        "after signing, or the signature belongs to another file",
        key->key_id_hex()));
  }

  // Global signature: signature || trusted comment.
  std::vector<unsigned char> global_msg;
  global_msg.reserve(signature.signature.size()
                     + signature.trusted_comment.size());
  global_msg.insert(
      global_msg.end(), signature.signature.begin(), signature.signature.end());
  global_msg.insert(global_msg.end(),
                    signature.trusted_comment.begin(),
                    signature.trusted_comment.end());
  if (::crypto_sign_verify_detached(signature.global_signature.data(),
                                    global_msg.data(),
                                    global_msg.size(),
                                    key->public_key.data())
      != 0)
  {
    return std::unexpected(
        "the trusted comment of the signature was changed after signing");
  }
  return MinisignVerified {
      .key_id = key->key_id_hex(),
      .trusted_comment = signature.trusted_comment,
      .algorithm = signature.prehashed() ? "ED" : "Ed",
  };
}

// ─── Signing (opt-in output certificate) ─────────────────────────────────

namespace
{

[[nodiscard]] std::string to_base64(std::span<const unsigned char> bin)
{
  std::string out(
      sodium_base64_encoded_len(bin.size(), sodium_base64_VARIANT_ORIGINAL),
      '\0');
  ::sodium_bin2base64(out.data(),
                      out.size(),
                      bin.data(),
                      bin.size(),
                      sodium_base64_VARIANT_ORIGINAL);
  out.resize(out.size() - 1);  // drop the NUL terminator
  return out;
}

}  // namespace

std::string MinisignSecretKey::key_id_hex() const
{
  return minisign_key_id_hex(key_id);
}

void MinisignSecretKey::wipe() noexcept
{
  ::sodium_memzero(secret_key.data(), secret_key.size());
}

MinisignSecretKey::~MinisignSecretKey()
{
  wipe();
}

std::string MinisignSecretKey::public_key_text() const
{
  std::array<unsigned char, 2 + 8 + 32> raw {'E', 'd'};
  std::ranges::copy(key_id, raw.begin() + 2);
  std::ranges::copy(std::span {secret_key}.subspan(32), raw.begin() + 10);
  return std::format("untrusted comment: minisign public key {}\n{}\n",
                     key_id_hex(),
                     to_base64(raw));
}

std::string MinisignPublicKey::base64() const
{
  std::array<unsigned char, 2 + 8 + 32> raw {'E', 'd'};
  std::ranges::copy(key_id, raw.begin() + 2);
  std::ranges::copy(public_key, raw.begin() + 10);
  return to_base64(raw);
}

std::expected<MinisignSecretKey, std::string> parse_minisign_secret_key(
    std::string_view text)
{
  if (!sodium_ready()) {
    return std::unexpected("libsodium initialisation failed");
  }
  std::string_view data;
  for (const auto line : split_lines(text)) {
    const auto t = ms_trim(line);
    if (t.empty() || t.starts_with(untrusted_prefix)) {
      continue;
    }
    if (!data.empty()) {
      return std::unexpected("not a minisign secret key (several lines)");
    }
    data = t;
  }
  constexpr std::size_t raw_size = 158;
  auto raw = decode_exact<raw_size>(data);
  if (!raw) {
    return std::unexpected("not a minisign secret key");
  }
  // Every copy of the key material is wiped on every exit path.
  const SecureWipe wipe_raw {raw->data(), raw->size()};
  const auto& r = *raw;
  if (r[0] != 'E' || r[1] != 'd') {
    return std::unexpected("not a minisign Ed25519 secret key");
  }
  if (r[2] != 0 || r[3] != 0) {
    return std::unexpected(
        "the secret key is encrypted: gtopt signs only with an unencrypted "
        "key (gtopt-cuts keygen); keep it readable by the run user only");
  }
  MinisignSecretKey key;
  std::ranges::copy(std::span {r}.subspan(54, 8), key.key_id.begin());
  std::ranges::copy(std::span {r}.subspan(62, 64), key.secret_key.begin());
  // checksum = BLAKE2b-256("Ed" || key_id || sk)
  std::array<unsigned char, 2 + 8 + 64> chk_in {'E', 'd'};
  const SecureWipe wipe_chk_in {chk_in.data(), chk_in.size()};
  std::ranges::copy(key.key_id, chk_in.begin() + 2);
  std::ranges::copy(key.secret_key, chk_in.begin() + 10);
  std::array<unsigned char, 32> chk {};
  if (::crypto_generichash(
          chk.data(), chk.size(), chk_in.data(), chk_in.size(), nullptr, 0)
      != 0)
  {
    return std::unexpected("secret key checksum: BLAKE2b failed");
  }
  if (::sodium_memcmp(chk.data(), r.data() + 126, chk.size()) != 0) {
    return std::unexpected("secret key checksum mismatch");
  }
  return key;
}

std::expected<std::string, std::string> sign_minisign(
    std::string_view message,
    const MinisignSecretKey& key,
    std::string_view trusted_comment)
{
  if (!sodium_ready()) {
    return std::unexpected("libsodium initialisation failed");
  }
  // The trusted comment is line 3 of the .minisig: a newline in it would
  // forge extra lines (and make the file unparsable).
  if (trusted_comment.find_first_of("\r\n") != std::string_view::npos) {
    return std::unexpected("the trusted comment must be a single line");
  }
  // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
  const auto* msg = reinterpret_cast<const unsigned char*>(message.data());
  // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
  std::array<unsigned char, crypto_generichash_BYTES_MAX> digest {};
  if (::crypto_generichash(
          digest.data(), digest.size(), msg, message.size(), nullptr, 0)
      != 0)
  {
    return std::unexpected("BLAKE2b prehash failed");
  }
  std::array<unsigned char, 2 + 8 + 64> line2 {'E', 'D'};
  std::ranges::copy(key.key_id, line2.begin() + 2);
  if (::crypto_sign_detached(line2.data() + 10,
                             nullptr,
                             digest.data(),
                             digest.size(),
                             key.secret_key.data())
      != 0)
  {
    return std::unexpected("Ed25519 signing failed");
  }
  std::vector<unsigned char> global_msg(line2.begin() + 10, line2.end());
  global_msg.insert(
      global_msg.end(), trusted_comment.begin(), trusted_comment.end());
  std::array<unsigned char, 64> global {};
  if (::crypto_sign_detached(global.data(),
                             nullptr,
                             global_msg.data(),
                             global_msg.size(),
                             key.secret_key.data())
      != 0)
  {
    return std::unexpected("Ed25519 signing of the trusted comment failed");
  }
  return std::format(
      "untrusted comment: signature from gtopt\n{}\ntrusted comment: "
      "{}\n{}\n",
      to_base64(line2),
      trusted_comment,
      to_base64(global));
}

}  // namespace gtopt
