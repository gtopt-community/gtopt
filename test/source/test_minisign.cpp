// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_minisign.cpp
 * @brief     minisign-compatible Ed25519 verification (stock-tool fixtures
 *            and libsodium-made test signatures)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/minisign.hpp>

#include "minisign_test_helpers.hpp"
#include "test_paths.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

[[nodiscard]] std::string ms_read(const fs::path& p)
{
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

[[nodiscard]] fs::path ms_fixture(std::string_view name)
{
  return fs::path {GTOPT_TEST_FIXTURES_DIR} / "minisign" / name;
}

/// The key id the stock minisign printed for the fixture key test.pub.
constexpr std::string_view ms_fixture_key_id = "BD74F9719C402B7E";

[[nodiscard]] std::vector<MinisignPublicKey> ms_keys(std::string_view text)
{
  auto keys = parse_minisign_public_keys(text);
  REQUIRE(keys.has_value());
  return keys.value_or(std::vector<MinisignPublicKey> {});
}

}  // namespace

TEST_CASE(
    "minisign: signatures made by the stock minisign tool verify")  // NOLINT
{
  const auto message = ms_read(ms_fixture("policy.json"));
  REQUIRE_FALSE(message.empty());
  const auto keys = ms_keys(ms_read(ms_fixture("test.pub")));
  REQUIRE(keys.size() == 1);
  CHECK(keys.front().key_id_hex() == ms_fixture_key_id);

  SUBCASE("pre-hashed ED signature (minisign default)")
  {
    auto sig =
        parse_minisign_signature(ms_read(ms_fixture("policy.json.minisig")));
    REQUIRE(sig.has_value());
    CHECK(sig->prehashed());
    CHECK(sig->key_id_hex() == ms_fixture_key_id);
    CHECK(sig->untrusted_comment == "signature from minisign secret key");
    const auto ok = verify_minisign(message, *sig, keys);
    REQUIRE(ok.has_value());
    CHECK(ok->key_id == ms_fixture_key_id);
    CHECK(ok->algorithm == "ED");
    CHECK(ok->trusted_comment == "gtopt test fixture");
  }

  SUBCASE("legacy Ed signature (minisign -l)")
  {
    auto sig = parse_minisign_signature(
        ms_read(ms_fixture("policy.json.legacy.minisig")));
    REQUIRE(sig.has_value());
    CHECK_FALSE(sig->prehashed());
    const auto ok = verify_minisign(message, *sig, keys);
    REQUIRE(ok.has_value());
    CHECK(ok->algorithm == "Ed");
    CHECK(ok->trusted_comment == "gtopt test fixture (legacy)");
  }

  SUBCASE("wrong key: the other fixture key is not the signer")
  {
    auto sig =
        parse_minisign_signature(ms_read(ms_fixture("policy.json.minisig")));
    REQUIRE(sig.has_value());
    const auto other = ms_keys(ms_read(ms_fixture("other.pub")));
    const auto bad = verify_minisign(message, *sig, other);
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().find("not a trusted key") != std::string::npos);
    CHECK(bad.error().find(ms_fixture_key_id) != std::string::npos);
  }

  SUBCASE("key rotation: a key list holding the signer verifies")
  {
    const auto both = ms_keys(ms_read(ms_fixture("other.pub"))
                              + ms_read(ms_fixture("test.pub")));
    REQUIRE(both.size() == 2);
    auto sig =
        parse_minisign_signature(ms_read(ms_fixture("policy.json.minisig")));
    REQUIRE(sig.has_value());
    CHECK(verify_minisign(message, *sig, both).has_value());
  }

  SUBCASE("tampered message: one byte appended")
  {
    auto sig =
        parse_minisign_signature(ms_read(ms_fixture("policy.json.minisig")));
    REQUIRE(sig.has_value());
    const auto bad = verify_minisign(message + " ", *sig, keys);
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().find("signature verification failed")
          != std::string::npos);
  }

  SUBCASE("tampered trusted comment")
  {
    auto text = ms_read(ms_fixture("policy.json.minisig"));
    const auto pos = text.find("gtopt test fixture");
    REQUIRE(pos != std::string::npos);
    text.replace(pos, 5, "GTOPT");
    auto sig = parse_minisign_signature(text);
    REQUIRE(sig.has_value());
    const auto bad = verify_minisign(message, *sig, keys);
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().find("trusted comment") != std::string::npos);
  }
}

TEST_CASE("minisign: libsodium-made signatures and the error paths")  // NOLINT
{
  const auto key = gtopt::test::ms_make_key();
  const auto keys = ms_keys(gtopt::test::ms_public_key_text(key));
  REQUIRE(keys.size() == 1);
  CHECK(keys.front().key_id_hex() == minisign_key_id_hex(key.key_id));
  const std::string message = "{\"hello\": \"world\"}\n";

  SUBCASE("ED and Ed round trip")
  {
    for (const bool legacy : {false, true}) {
      const auto sig = parse_minisign_signature(
          gtopt::test::ms_sign(message, key, "comment", legacy));
      REQUIRE(sig.has_value());
      CHECK(verify_minisign(message, *sig, keys).has_value());
    }
  }

  SUBCASE("CRLF line endings are accepted")
  {
    auto text = gtopt::test::ms_sign(message, key);
    std::string crlf;
    for (const char c : text) {
      if (c == '\n') {
        crlf += '\r';
      }
      crlf += c;
    }
    const auto sig = parse_minisign_signature(crlf);
    REQUIRE(sig.has_value());
    CHECK(verify_minisign(message, *sig, keys).has_value());
  }

  SUBCASE("a signature of another key with the same id is rejected")
  {
    auto other = gtopt::test::ms_make_key();
    other.key_id = key.key_id;  // forged key id
    const auto sig =
        parse_minisign_signature(gtopt::test::ms_sign(message, other));
    REQUIRE(sig.has_value());
    const auto bad = verify_minisign(message, *sig, keys);
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().find("verification failed") != std::string::npos);
  }

  SUBCASE("no trusted keys at all")
  {
    const auto sig =
        parse_minisign_signature(gtopt::test::ms_sign(message, key));
    REQUIRE(sig.has_value());
    const auto bad = verify_minisign(message, *sig, {});
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().find("trusted: none") != std::string::npos);
  }

  SUBCASE("malformed public keys")
  {
    CHECK_FALSE(parse_minisign_public_keys("").has_value());
    CHECK_FALSE(
        parse_minisign_public_keys("untrusted comment: only a comment\n")
            .has_value());
    CHECK_FALSE(parse_minisign_public_keys("RWQ=not-base64!\n").has_value());
    // Valid base64 but the wrong length.
    CHECK_FALSE(parse_minisign_public_keys("RWRhYmNk\n").has_value());
    // 42 bytes, but algorithm "XX" instead of "Ed".
    auto text = gtopt::test::ms_public_key_text(key);
    const auto line = text.substr(text.find('\n') + 1);
    std::vector<unsigned char> raw {'X', 'X'};
    raw.insert(raw.end(), key.key_id.begin(), key.key_id.end());
    raw.insert(raw.end(), key.pk.begin(), key.pk.end());
    const auto bad_alg =
        parse_minisign_public_keys(gtopt::test::ms_b64(raw) + "\n");
    REQUIRE_FALSE(bad_alg.has_value());
    CHECK(bad_alg.error().find("algorithm") != std::string::npos);
    CHECK(parse_minisign_public_keys(line).has_value());
  }

  SUBCASE("malformed signatures")
  {
    const auto good = gtopt::test::ms_sign(message, key);
    std::vector<std::string> lines;
    for (std::size_t b = 0, e = 0; b < good.size(); b = e + 1) {
      e = good.find('\n', b);
      lines.emplace_back(good.substr(b, e - b));
    }
    REQUIRE(lines.size() == 4);
    const auto join = [](const std::vector<std::string>& v)
    {
      std::string s;
      for (const auto& l : v) {
        s += l + "\n";
      }
      return s;
    };

    CHECK_FALSE(parse_minisign_signature("").has_value());
    CHECK_FALSE(parse_minisign_signature(lines[0] + "\n").has_value());

    auto v = lines;
    v[0] = "comment: x";
    CHECK(parse_minisign_signature(join(v)).error().find("line 1")
          != std::string::npos);
    v = lines;
    v[2] = "comment: x";
    CHECK(parse_minisign_signature(join(v)).error().find("line 3")
          != std::string::npos);
    v = lines;
    v[1] = "AAAA";
    CHECK(parse_minisign_signature(join(v)).error().find("line 2")
          != std::string::npos);
    v = lines;
    v[3] = "AAAA";
    CHECK(parse_minisign_signature(join(v)).error().find("line 4")
          != std::string::npos);
    // Unknown algorithm "Xd".
    v = lines;
    std::vector<unsigned char> raw(74, 0);
    raw[0] = 'X';
    raw[1] = 'd';
    v[1] = gtopt::test::ms_b64(raw);
    CHECK(parse_minisign_signature(join(v)).error().find("algorithm")
          != std::string::npos);
  }
}
