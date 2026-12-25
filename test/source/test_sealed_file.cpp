// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/sealed_file.hpp>
#include <sodium.h>

#include "tmp_dir_helpers.hpp"

#ifndef _WIN32
#  include <sys/stat.h>
#endif

using namespace gtopt;
namespace fs = std::filesystem;

namespace
{

[[nodiscard]] std::vector<unsigned char> bytes_of(std::string_view s)
{
  return {s.begin(), s.end()};
}

[[nodiscard]] std::string text_of(const seal::PlainBuffer& b)
{
  return std::string {b.view()};
}

void write_file(const fs::path& p, std::string_view text)
{
  std::ofstream f(p, std::ios::binary | std::ios::trunc);
  f << text;
}

// Sealed by the Python twin (gtopt_shared.sealed_file.seal) to the key
// below, role "table:ReserveMarket/interop.parquet", chunk 1024.
constexpr std::string_view py_secret_key =
    "# test key\ngtseal-sk1:AQIDBAUGBwgJCgsMDQ4PEBESExQVFhcYGRobHB0eHyA=\n";
constexpr std::string_view py_key_id = "4c36a74339647fe1";
constexpr std::string_view py_vector_b64 =
    "R1RTRUFMAAEBACMAdGFibGU6UmVzZXJ2ZU1hcmtldC9pbnRlcm9wLnBhcnF1ZXQBTDanQzlk"
    "f+FXKgByCXtPUzGFWBFQn8k+VleuviGNT6icCBMZNWMacYNEqhsRtzJSVLQnNqZ9JBAhcqNt"
    "BArbt/xrKiXdfjmRvpmxDwtJCdgASjRl8sWqLQAEAADTElXALNFgrGyiA+kNP2XL2AlSQrWQ"
    "oMS/Cqy7dDtID3PQJqv6IXCYPpkGeXhbn9xZq3m20lVaXvYGDxGbmdyOL1/ZsleN95au35Id"
    "uXA53T/BXWfjM+nwwL9nrf79SS0tNw==";

[[nodiscard]] std::vector<unsigned char> b64_decode(std::string_view b64)
{
  std::vector<unsigned char> out(b64.size());
  std::size_t len = 0;
  REQUIRE(::sodium_base642bin(out.data(),
                              out.size(),
                              b64.data(),
                              b64.size(),
                              nullptr,
                              &len,
                              nullptr,
                              sodium_base64_VARIANT_ORIGINAL)
          == 0);
  out.resize(len);
  return out;
}

}  // namespace

TEST_CASE("sealed file: round trip of every size")  // NOLINT
{
  const auto key = seal::SecretKey::generate();
  REQUIRE(key.valid());
  const std::vector<seal::PublicKey> to {key.public_key()};
  for (const std::size_t n : {0UZ, 1UZ, 1024UZ, 3072UZ, 3079UZ}) {
    std::vector<unsigned char> plain(n);
    // randombytes_buf is declared nonnull and an empty vector's data() is
    // nullptr: UBSan aborts on the n = 0 case without the guard.
    if (!plain.empty()) {
      ::randombytes_buf(plain.data(), plain.size());
    }
    const auto sealed = seal::seal(plain, "role-a", to, 1024);
    REQUIRE(sealed.has_value());
    CHECK(seal::is_sealed(*sealed));
    const auto opened = seal::open(*sealed, "role-a", key);
    REQUIRE(opened.has_value());
    REQUIRE((*opened)->size() == n);
    CHECK(std::equal(plain.begin(), plain.end(), (*opened)->data()));
  }
}

TEST_CASE("sealed file: streaming writer equals one-shot seal")  // NOLINT
{
  const auto key = seal::SecretKey::generate();
  const std::vector<seal::PublicKey> to {key.public_key()};
  std::string plain;
  for (int i = 0; i < 500; ++i) {
    plain += std::format("row {},987654.321\n", i);
  }
  auto w = seal::SealWriter::start("output:x.csv", to, 1024);
  REQUIRE(w.has_value());
  std::vector<unsigned char> out = w->header();
  // Uneven pieces, incl. empty ones and ones spanning chunks.
  std::size_t pos = 0;
  for (const std::size_t piece : {0UZ, 7UZ, 1017UZ, 1UZ, 3000UZ, 0UZ}) {
    const auto n = std::min(piece, plain.size() - pos);
    const auto b = bytes_of(std::string_view {plain}.substr(pos, n));
    w->update(b, out);
    pos += n;
  }
  const auto rest = bytes_of(std::string_view {plain}.substr(pos));
  w->update(rest, out);
  w->finish(out);
  CHECK(w->finished());
  w->finish(out);  // idempotent
  const std::string as_text(out.begin(), out.end());
  CHECK(as_text.find("987654.321") == std::string::npos);
  const auto opened = seal::open(out, "output:x.csv", key);
  REQUIRE(opened.has_value());
  CHECK(text_of(**opened) == plain);
}

TEST_CASE("sealed file: wrong key, recipients, role")  // NOLINT
{
  const auto k1 = seal::SecretKey::generate();
  const auto k2 = seal::SecretKey::generate();
  const auto k3 = seal::SecretKey::generate();
  const std::vector<seal::PublicKey> to {k1.public_key(), k2.public_key()};
  const auto sealed = seal::seal(bytes_of("abc"), "planning:delta.json", to);
  REQUIRE(sealed.has_value());

  CHECK(seal::open(*sealed, "planning:delta.json", k1).has_value());
  CHECK(seal::open(*sealed, "planning:delta.json", k2).has_value());

  const auto wrong = seal::open(*sealed, "planning:delta.json", k3);
  REQUIRE_FALSE(wrong.has_value());
  CHECK(wrong.error().contains("not sealed to this key"));

  const auto role = seal::open(*sealed, "table:ReserveMarket/x.parquet", k1);
  REQUIRE_FALSE(role.has_value());
  CHECK(role.error().contains("role mismatch"));

  const auto info = seal::inspect(*sealed);
  REQUIRE(info.has_value());
  CHECK(info->role == "planning:delta.json");
  REQUIRE(info->key_ids.size() == 2);
  CHECK(info->key_ids[0] == k1.key_id());
  CHECK(info->key_ids[1] == k2.key_id());
  CHECK(info->version == 1);

  const seal::SecretKey none;
  CHECK_FALSE(seal::open(*sealed, "planning:delta.json", none).has_value());
  CHECK_FALSE(seal::seal(bytes_of("x"), "r", {}).has_value());
  CHECK_FALSE(
      seal::seal(bytes_of("x"), std::string(2000, 'r'), to).has_value());
  CHECK_FALSE(seal::seal(bytes_of("x"), "r", to, 10).has_value());
}

TEST_CASE("sealed file: tampering and truncation are refused")  // NOLINT
{
  const auto key = seal::SecretKey::generate();
  const std::vector<seal::PublicKey> to {key.public_key()};
  std::vector<unsigned char> plain(5000, 'x');
  const auto sealed = seal::seal(plain, "role-x", to, 1024);
  REQUIRE(sealed.has_value());
  const auto info = seal::inspect(*sealed);
  REQUIRE(info.has_value());
  const auto flip = [&](std::size_t pos)
  {
    auto b = *sealed;
    b[pos] ^= 0x01U;
    return seal::open(b, "role-x", key);
  };
  // role byte, chunk size, header MAC: header authentication
  CHECK_FALSE(flip(12).has_value());
  CHECK(flip(12).error().contains("header authentication"));
  CHECK_FALSE(flip(info->header_size - 1).has_value());
  // wrapped file key
  CHECK(flip(12 + 6 + 1 + 20).error().contains("cannot be unwrapped"));
  // key id
  CHECK(flip(12 + 6 + 1).error().contains("not sealed to this key"));
  // payload chunks
  for (const auto pos :
       {info->header_size + 3, info->header_size + 2000, sealed->size() - 1})
  {
    const auto r = flip(pos);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("payload authentication"));
  }
  // truncated: whole chunks dropped -> no FINAL tag
  {
    const std::size_t whole =
        info->header_size + (std::size_t {3} * (1024 + 17));
    const std::vector<unsigned char> cut(
        sealed->begin(), sealed->begin() + static_cast<long>(whole));
    const auto r = seal::open(cut, "role-x", key);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("no final chunk"));
  }
  // extended: bytes after the final chunk
  {
    auto longer = *sealed;
    longer.insert(longer.end(), sealed->end() - 40, sealed->end());
    CHECK_FALSE(seal::open(longer, "role-x", key).has_value());
  }
  CHECK_FALSE(seal::inspect(bytes_of("not sealed at all")).has_value());
  CHECK_FALSE(seal::open(bytes_of("GTSEAL"), "r", key).has_value());
}

TEST_CASE("sealed file: Python twin interop")  // NOLINT
{
  const auto key = seal::parse_secret_key(py_secret_key);
  REQUIRE(key.has_value());
  CHECK(key->key_id() == py_key_id);
  const auto vec = b64_decode(py_vector_b64);
  const auto opened =
      seal::open(vec, "table:ReserveMarket/interop.parquet", *key);
  REQUIRE(opened.has_value());
  CHECK(text_of(**opened) == "interop price 987654.321\n");
}

TEST_CASE("sealed file: key files")  // NOLINT
{
  const auto dir = test::unique_test_dir("seal_keys");
  const auto key = seal::SecretKey::generate();
  const auto kpath = dir / "op.key";
  write_file(kpath, seal::format_secret_key(key));
  const auto ppath = dir / "op.pub";
  write_file(ppath, seal::format_public_key(key.public_key()));

  const auto pk = seal::load_public_key_file(ppath);
  REQUIRE(pk.has_value());
  CHECK(*pk == key.public_key());

#ifndef _WIN32
  ::chmod(kpath.c_str(), 0600);
  {
    const auto k = seal::load_secret_key_file(kpath);
    REQUIRE(k.has_value());
    CHECK(k->public_key() == key.public_key());
  }
  SUBCASE("group / world bits refused")
  {
    for (const unsigned mode : {0640U, 0604U, 0610U}) {
      ::chmod(kpath.c_str(), mode);
      const auto k = seal::load_secret_key_file(kpath);
      REQUIRE_FALSE(k.has_value());
      CHECK(k.error().contains("permission bits"));
    }
  }
  SUBCASE("symlink refused")
  {
    const auto link = dir / "link.key";
    fs::create_symlink(kpath, link);
    const auto k = seal::load_secret_key_file(link);
    REQUIRE_FALSE(k.has_value());
    CHECK(k.error().contains("symlink"));
  }
  SUBCASE("missing / malformed")
  {
    CHECK_FALSE(seal::load_secret_key_file(dir / "none.key").has_value());
    const auto bad = dir / "bad.key";
    write_file(bad, "gtseal-sk1:!!!\n");
    ::chmod(bad.c_str(), 0600);
    CHECK_FALSE(seal::load_secret_key_file(bad).has_value());
    CHECK_FALSE(seal::parse_public_key("hello").has_value());
    CHECK_FALSE(seal::parse_secret_key("gtseal-sk1:AAAA").has_value());
  }
#endif
}
