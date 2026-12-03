/**
 * @file      sha256.cpp
 * @brief     FIPS 180-4 SHA-256 (self-contained, no OpenSSL dependency)
 * @date      2026-11-25
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <format>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/sha256.hpp>

namespace gtopt
{

namespace
{

constexpr std::array<std::uint32_t, 64> k_round {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

}  // namespace

void Sha256::process_block(std::span<const std::byte, 64> block) noexcept
{
  const auto u = [&block](std::size_t i)
  { return std::to_integer<std::uint32_t>(block[i]); };
  std::array<std::uint32_t, 64> w {};
  for (std::size_t i = 0; i < 16; ++i) {
    w[i] = (u(i * 4) << 24U) | (u((i * 4) + 1) << 16U) | (u((i * 4) + 2) << 8U)
        | u((i * 4) + 3);
  }
  for (std::size_t i = 16; i < 64; ++i) {
    const auto s0 =
        std::rotr(w[i - 15], 7) ^ std::rotr(w[i - 15], 18) ^ (w[i - 15] >> 3U);
    const auto s1 =
        std::rotr(w[i - 2], 17) ^ std::rotr(w[i - 2], 19) ^ (w[i - 2] >> 10U);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  auto [a, b, c, d, e, f, g, hh] = m_h_;
  for (std::size_t i = 0; i < 64; ++i) {
    const auto s1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
    const auto ch = (e & f) ^ (~e & g);
    const auto t1 = hh + s1 + ch + k_round[i] + w[i];
    const auto s0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
    const auto maj = (a & b) ^ (a & c) ^ (b & c);
    const auto t2 = s0 + maj;
    hh = g;
    g = f;
    f = e;
    e = d + t1;
    d = c;
    c = b;
    b = a;
    a = t1 + t2;
  }
  for (std::size_t i = 0; const auto v : {a, b, c, d, e, f, g, hh}) {
    m_h_[i++] += v;
  }
}

void Sha256::update(std::span<const std::byte> data) noexcept
{
  m_total_ += data.size();
  // Top up a partially filled block first.
  if (m_buf_len_ != 0) {
    const auto take = std::min(data.size(), m_buf_.size() - m_buf_len_);
    std::ranges::copy(data.first(take),
                      m_buf_.begin() + static_cast<std::ptrdiff_t>(m_buf_len_));
    m_buf_len_ += take;
    data = data.subspan(take);
    if (m_buf_len_ < m_buf_.size()) {
      return;
    }
    process_block(m_buf_);
    m_buf_len_ = 0;
  }
  while (data.size() >= 64) {
    process_block(data.first<64>());
    data = data.subspan(64);
  }
  std::ranges::copy(data, m_buf_.begin());
  m_buf_len_ = data.size();
}

void Sha256::update(std::string_view data) noexcept
{
  update(std::as_bytes(std::span(data)));
}

std::string Sha256::hex_digest()
{
  // Tail: the buffered bytes, 0x80, zeros, then the 64-bit bit length.
  const std::uint64_t bits = m_total_ * 8U;
  std::array<std::byte, 128> tail {};
  std::ranges::copy(std::span(m_buf_).first(m_buf_len_), tail.begin());
  tail[m_buf_len_] = std::byte {0x80};
  const std::size_t tail_len = m_buf_len_ + 9 <= 64 ? 64 : 128;
  for (std::size_t i = 0; i < 8; ++i) {
    tail[tail_len - 1 - i] = static_cast<std::byte>(bits >> (i * 8U));
  }
  for (std::size_t off = 0; off < tail_len; off += 64) {
    process_block(std::span<const std::byte, 64>(tail.data() + off, 64));
  }

  std::string out;
  out.reserve(64);
  for (const auto v : m_h_) {
    std::format_to(std::back_inserter(out), "{:08x}", v);
  }
  *this = Sha256 {};
  return out;
}

std::string sha256_hex(std::span<const std::byte> data)
{
  Sha256 h;
  h.update(data);
  return h.hex_digest();
}

std::string sha256_hex(std::string_view data)
{
  return sha256_hex(std::as_bytes(std::span(data)));
}

std::optional<std::string> sha256_file_hex(const std::filesystem::path& path)
{
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return std::nullopt;
  }
  constexpr std::size_t chunk = std::size_t {1} << 20U;
  std::vector<char> buf(chunk);
  Sha256 h;
  while (in) {
    in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
    const auto got = in.gcount();
    if (got > 0) {
      h.update(std::string_view(buf.data(), static_cast<std::size_t>(got)));
    }
  }
  if (in.bad()) {
    return std::nullopt;
  }
  return h.hex_digest();
}

}  // namespace gtopt
