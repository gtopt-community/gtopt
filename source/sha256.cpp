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
#include <cstdlib>
#include <format>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/sha256.hpp>

#if defined(GTOPT_SHA256_SHANI) && defined(__x86_64__) \
    && (defined(__GNUC__) || defined(__clang__))
#  define GTOPT_SHA256_HAVE_SHANI 1
#  include <immintrin.h>
#else
#  define GTOPT_SHA256_HAVE_SHANI 0
#endif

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

namespace
{

/// One 64-byte block, plain C++ (FIPS 180-4 section 6.2.2).
void compress_block_portable(std::array<std::uint32_t, 8>& state,
                             std::span<const std::byte, 64> block) noexcept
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
  auto [a, b, c, d, e, f, g, hh] = state;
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
    state[i++] += v;
  }
}

void compress_portable(std::array<std::uint32_t, 8>& state,
                       std::span<const std::byte> blocks) noexcept
{
  for (; blocks.size() >= 64; blocks = blocks.subspan(64)) {
    compress_block_portable(state, blocks.first<64>());
  }
}

#if GTOPT_SHA256_HAVE_SHANI
/// The x86 SHA extensions: four rounds per pair of sha256rnds2, message
/// schedule with sha256msg1/msg2 (Intel, "New Instructions Supporting
/// the Secure Hash Algorithm on Intel Architecture Processors", 2013).
/// The state is kept as ABEF / CDGH, the layout sha256rnds2 works on.
// NOLINTBEGIN(portability-simd-intrinsics,cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays,cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-pointer-arithmetic)
__attribute__((target("sha,sse4.1,ssse3"))) void compress_shani(
    std::array<std::uint32_t, 8>& state,
    std::span<const std::byte> blocks) noexcept
{
  const __m128i byteswap =
      _mm_set_epi64x(0x0c0d0e0f08090a0bLL, 0x0405060700010203LL);

  __m128i tmp = _mm_loadu_si128(reinterpret_cast<const __m128i*>(state.data()));
  __m128i cdgh = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&state[4]));
  tmp = _mm_shuffle_epi32(tmp, 0xB1);  // CDAB
  cdgh = _mm_shuffle_epi32(cdgh, 0x1B);  // EFGH
  __m128i abef = _mm_alignr_epi8(tmp, cdgh, 8);  // ABEF
  cdgh = _mm_blend_epi16(cdgh, tmp, 0xF0);  // CDGH

  for (; blocks.size() >= 64; blocks = blocks.subspan(64)) {
    const __m128i abef_save = abef;
    const __m128i cdgh_save = cdgh;
    __m128i msg[4];  // std::array<__m128i> drops the vector attributes
    for (std::size_t j = 0; j < 4; ++j) {
      msg[j] = _mm_shuffle_epi8(
          _mm_loadu_si128(
              reinterpret_cast<const __m128i*>(blocks.data() + (16 * j))),
          byteswap);
    }
    for (std::size_t i = 0; i < 16; ++i) {
      // Rounds 4i .. 4i+3 with message words W[4i .. 4i+3].
      __m128i wk = _mm_add_epi32(
          msg[i & 3U],
          _mm_loadu_si128(reinterpret_cast<const __m128i*>(&k_round[4 * i])));
      cdgh = _mm_sha256rnds2_epu32(cdgh, abef, wk);
      wk = _mm_shuffle_epi32(wk, 0x0E);
      abef = _mm_sha256rnds2_epu32(abef, cdgh, wk);
      if (i < 12) {
        // W[4i+16 .. 4i+19] = sigma1(W[t-2]) + W[t-7] + sigma0(W[t-15])
        // + W[t-16]; it replaces W[4i .. 4i+3], used for the last time.
        __m128i w = _mm_sha256msg1_epu32(msg[i & 3U], msg[(i + 1) & 3U]);
        w = _mm_add_epi32(
            w, _mm_alignr_epi8(msg[(i + 3) & 3U], msg[(i + 2) & 3U], 4));
        msg[i & 3U] = _mm_sha256msg2_epu32(w, msg[(i + 3) & 3U]);
      }
    }
    abef = _mm_add_epi32(abef, abef_save);
    cdgh = _mm_add_epi32(cdgh, cdgh_save);
  }

  tmp = _mm_shuffle_epi32(abef, 0x1B);  // FEBA
  cdgh = _mm_shuffle_epi32(cdgh, 0xB1);  // DCHG
  abef = _mm_blend_epi16(tmp, cdgh, 0xF0);  // DCBA
  cdgh = _mm_alignr_epi8(cdgh, tmp, 8);  // HGFE
  _mm_storeu_si128(reinterpret_cast<__m128i*>(state.data()), abef);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(&state[4]), cdgh);
}
// NOLINTEND(portability-simd-intrinsics,cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays,cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-pointer-arithmetic)

bool cpu_has_shani() noexcept
{
  __builtin_cpu_init();
  // __builtin_cpu_supports is int on GCC, bool on Clang.
  const bool sha = __builtin_cpu_supports("sha");
  const bool sse41 = __builtin_cpu_supports("sse4.1");
  const bool ssse3 = __builtin_cpu_supports("ssse3");
  return sha && sse41 && ssse3;
}
#endif

/// The backend Sha256 uses: shani when available, unless
/// GTOPT_SHA256_BACKEND=portable.  Chosen once per process.
detail::Sha256Backend active_backend() noexcept
{
  static const detail::Sha256Backend backend = []
  {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): read once, at first use
    const char* env = std::getenv("GTOPT_SHA256_BACKEND");
    if (env != nullptr && std::string_view {env} == "portable") {
      return detail::Sha256Backend::portable;
    }
    return detail::sha256_backend_available(detail::Sha256Backend::shani)
        ? detail::Sha256Backend::shani
        : detail::Sha256Backend::portable;
  }();
  return backend;
}

}  // namespace

bool detail::sha256_backend_available(Sha256Backend backend) noexcept
{
  switch (backend) {
    case Sha256Backend::portable:
      return true;
    case Sha256Backend::shani:
#if GTOPT_SHA256_HAVE_SHANI
    {
      static const bool has = cpu_has_shani();
      return has;
    }
#else
      return false;
#endif
  }
  return false;
}

void detail::sha256_compress(Sha256Backend backend,
                             std::array<std::uint32_t, 8>& state,
                             std::span<const std::byte> blocks) noexcept
{
#if GTOPT_SHA256_HAVE_SHANI
  if (backend == Sha256Backend::shani) {
    compress_shani(state, blocks);
    return;
  }
#else
  static_cast<void>(backend);
#endif
  compress_portable(state, blocks);
}

std::string_view sha256_backend() noexcept
{
  return active_backend() == detail::Sha256Backend::shani ? "shani"
                                                          : "portable";
}

void Sha256::process_blocks(std::span<const std::byte> blocks) noexcept
{
  detail::sha256_compress(active_backend(), m_h_, blocks);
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
    process_blocks(m_buf_);
    m_buf_len_ = 0;
  }
  const auto whole = data.size() - (data.size() % 64);
  process_blocks(data.first(whole));
  data = data.subspan(whole);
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
  process_blocks(std::span(tail).first(tail_len));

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
