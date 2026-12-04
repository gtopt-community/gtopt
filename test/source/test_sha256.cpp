// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sha256.cpp
 * @brief     sha256_hex against the FIPS 180-4 / NIST test vectors
 * @date      2026-11-25
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/sha256.hpp>
#include <unistd.h>

using namespace gtopt;

TEST_CASE("sha256_hex - standard test vectors")  // NOLINT
{
  SUBCASE("empty")
  {
    CHECK(
        sha256_hex("")
        == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  }
  SUBCASE("abc")
  {
    CHECK(
        sha256_hex("abc")
        == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  }
  SUBCASE("56 bytes: the padding needs a second block")
  {
    CHECK(
        sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")
        == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  }
  SUBCASE("55 and 64 bytes")
  {
    CHECK(
        sha256_hex(std::string(55, 'a'))
        == "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318");
    CHECK(
        sha256_hex(std::string(64, 'a'))
        == "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb");
  }
  SUBCASE("896-bit message (two blocks)")
  {
    CHECK(
        sha256_hex("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmn"
                   "hijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu")
        == "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");
  }
  SUBCASE("one million 'a'")
  {
    CHECK(
        sha256_hex(std::string(1'000'000, 'a'))
        == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
  }
  SUBCASE("byte-span and string overloads agree")
  {
    const std::string s = "hello world";
    CHECK(sha256_hex(std::as_bytes(std::span(s))) == sha256_hex(s));
  }
}

TEST_CASE("Sha256 - incremental updates match the one-shot digest")  // NOLINT
{
  const std::string msg(1'000'003, 'q');
  const auto expected = sha256_hex(msg);

  SUBCASE("odd chunk sizes straddle block boundaries")
  {
    for (const std::size_t step : {1UZ, 3UZ, 63UZ, 64UZ, 65UZ, 4097UZ}) {
      Sha256 h;
      for (std::size_t off = 0; off < msg.size(); off += step) {
        h.update(std::string_view(msg).substr(off, step));
      }
      CHECK(h.size() == msg.size());
      CHECK(h.hex_digest() == expected);
    }
  }
  SUBCASE("hex_digest resets the hasher")
  {
    Sha256 h;
    h.update("abc");
    CHECK(
        h.hex_digest()
        == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(h.size() == 0);
    CHECK(
        h.hex_digest()
        == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  }
}

TEST_CASE("sha256_file_hex - streams a file")  // NOLINT
{
  const auto path = std::filesystem::temp_directory_path()
      / std::format("gtopt_sha256_file_{}.bin", ::getpid());
  const std::string payload((3 * (1U << 20U)) + 17, 'z');
  {
    std::ofstream out(path, std::ios::binary);
    out << payload;
  }
  CHECK(sha256_file_hex(path).value_or("") == sha256_hex(payload));
  std::filesystem::remove(path);
  CHECK_FALSE(sha256_file_hex(path).has_value());
}

namespace
{

using gtopt::detail::Sha256Backend;

constexpr std::array<std::uint32_t, 8> sha256_test_init {
    0x6a09e667,
    0xbb67ae85,
    0x3c6ef372,
    0xa54ff53a,
    0x510e527f,
    0x9b05688c,
    0x1f83d9ab,
    0x5be0cd19,
};

/// The backends this build and CPU can run (portable always).
std::vector<Sha256Backend> sha256_test_backends()
{
  std::vector<Sha256Backend> out {Sha256Backend::portable};
  if (detail::sha256_backend_available(Sha256Backend::shani)) {
    out.push_back(Sha256Backend::shani);
  }
  return out;
}

std::vector<std::byte> sha256_test_random_bytes(std::size_t n,
                                                std::uint32_t seed)
{
  std::mt19937 rng {seed};
  std::uniform_int_distribution<int> dist {0, 255};
  std::vector<std::byte> out(n);
  for (auto& b : out) {
    b = static_cast<std::byte>(dist(rng));
  }
  return out;
}

}  // namespace

TEST_CASE("sha256 backends - selection and availability")  // NOLINT
{
  CHECK(detail::sha256_backend_available(Sha256Backend::portable));
  const auto name = sha256_backend();
  CHECK((name == "shani" || name == "portable"));
  if (name == "shani") {
    CHECK(detail::sha256_backend_available(Sha256Backend::shani));
  }
  MESSAGE("SHA-256 backend in use: " << name);
}

TEST_CASE(  // NOLINT
    "sha256 backends - each backend compresses the padded 'abc' block to "
    "the FIPS 180-4 digest")
{
  // FIPS 180-4 example: "abc", then 0x80, zeros, and the 64-bit bit
  // length (24) in the last 8 bytes: one block.
  std::array<std::byte, 64> block {};
  block[0] = std::byte {'a'};
  block[1] = std::byte {'b'};
  block[2] = std::byte {'c'};
  block[3] = std::byte {0x80};
  block[63] = std::byte {24};
  constexpr std::array<std::uint32_t, 8> expected {
      0xba7816bf,
      0x8f01cfea,
      0x414140de,
      0x5dae2223,
      0xb00361a3,
      0x96177a9c,
      0xb410ff61,
      0xf20015ad,
  };
  for (const auto backend : sha256_test_backends()) {
    CAPTURE(static_cast<int>(backend));
    auto state = sha256_test_init;
    detail::sha256_compress(backend, state, block);
    CHECK(state == expected);
  }
}

TEST_CASE(  // NOLINT
    "sha256 backends - shani and portable give the same state on random "
    "data")
{
  if (!detail::sha256_backend_available(Sha256Backend::shani)) {
    MESSAGE("no SHA extensions on this CPU/build: comparison skipped");
    return;
  }
  for (std::uint32_t seed = 1; seed <= 200; ++seed) {
    const std::size_t n_blocks = 1 + (seed % 37U);
    const auto data = sha256_test_random_bytes(64UZ * n_blocks, seed);
    // Start from a random state too, not only the initial one.
    std::mt19937 rng {static_cast<std::mt19937::result_type>(seed) * 7919U};
    std::array<std::uint32_t, 8> start {};
    for (auto& w : start) {
      w = static_cast<std::uint32_t>(rng());
    }
    auto a = start;
    auto b = start;
    detail::sha256_compress(Sha256Backend::portable, a, data);
    detail::sha256_compress(Sha256Backend::shani, b, data);
    CAPTURE(seed);
    CHECK(a == b);
  }
}

TEST_CASE(  // NOLINT
    "sha256 backends - every length 0..300 and random splits give the "
    "one-shot digest")
{
  for (std::size_t len = 0; len <= 300; ++len) {
    const auto data =
        sha256_test_random_bytes(len, static_cast<std::uint32_t>(len) + 11U);
    const auto one_shot = sha256_hex(std::span(data));
    std::mt19937 rng {(static_cast<std::mt19937::result_type>(len) * 31U) + 5U};
    Sha256 h;
    std::size_t off = 0;
    while (off < len) {
      std::uniform_int_distribution<std::size_t> step {1, 130};
      const auto take = std::min(step(rng), len - off);
      h.update(std::span(data).subspan(off, take));
      off += take;
    }
    CAPTURE(len);
    CHECK(h.hex_digest() == one_shot);
  }
}

TEST_CASE(  // NOLINT
    "sha256 backends - each backend reproduces the one-million-'a' "
    "digest through the block API")
{
  // 1'000'000 = 15625 blocks of 64 'a', then one padding block (0x80,
  // zeros, bit length 8'000'000).
  const std::vector<std::byte> blocks(1'000'000, std::byte {'a'});
  std::array<std::byte, 64> pad {};
  pad[0] = std::byte {0x80};
  constexpr std::uint64_t bits = 8'000'000;
  for (std::size_t i = 0; i < 8; ++i) {
    pad[63 - i] = static_cast<std::byte>(bits >> (8 * i));
  }
  constexpr std::array<std::uint32_t, 8> expected {
      0xcdc76e5c,
      0x9914fb92,
      0x81a1c7e2,
      0x84d73e67,
      0xf1809a48,
      0xa497200e,
      0x046d39cc,
      0xc7112cd0,
  };
  for (const auto backend : sha256_test_backends()) {
    CAPTURE(static_cast<int>(backend));
    auto state = sha256_test_init;
    detail::sha256_compress(backend, state, blocks);
    detail::sha256_compress(backend, state, pad);
    CHECK(state == expected);
  }
}
