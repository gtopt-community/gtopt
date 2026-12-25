// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_utf8.cpp
 * @brief     UTF-8 helpers (gtopt/utf8_names.hpp): decoding, folding, edit
 *            distance and the ranking of "did you mean ...?" hints with
 *            Spanish element names
 */

#include <algorithm>
#include <array>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/constraint_parser.hpp>
#include <gtopt/utf8_names.hpp>

using namespace gtopt;

namespace utf8_test  // unique outer namespace (unity-build safe)
{
namespace
{

// "Concepción" precomposed (NFC, U+00F3) and decomposed (NFD, o + U+0301)
constexpr std::string_view nfc_concepcion = "Concepci\u00f3n";
constexpr std::string_view nfd_concepcion = "Concepcio\u0301n";

[[nodiscard]] bool is_valid_utf8_text(std::string_view s)
{
  return !find_invalid_utf8(s).has_value();
}

}  // namespace
}  // namespace utf8_test

using namespace utf8_test;

TEST_CASE("utf8 - code points of Spanish names")  // NOLINT
{
  CHECK(utf8_code_points("Colb\u00fan") == U"Colb\u00fan");
  CHECK(utf8_code_points("Colb\u00fan").size() == 6);
  CHECK(utf8_code_points("\u00d1uble") == U"\u00d1uble");
  CHECK(utf8_code_points("Los \u00c1ngeles") == U"Los \u00c1ngeles");
  CHECK(utf8_code_points("G\u00fcemes") == U"G\u00fcemes");
  CHECK(utf8_code_points(nfc_concepcion).size() == 10);
  CHECK(utf8_code_points(nfd_concepcion).size() == 11);
  // 3- and 4-byte sequences
  CHECK(utf8_code_points("\u20ac \U0001F600") == U"\u20ac \U0001F600");

  SUBCASE("invalid bytes decode as U+FFFD, one per byte")
  {
    CHECK(utf8_code_points("a\xff") == U"a\ufffd");
    CHECK(utf8_code_points("\xc3") == U"\ufffd");  // truncated
    CHECK(utf8_code_points("\xc3(") == U"\ufffd(");
    CHECK(utf8_code_points("\xe2\x82") == U"\ufffd\ufffd");
    CHECK(utf8_code_points("\xc0\xaf") == U"\ufffd\ufffd");  // overlong
    CHECK(utf8_code_points("\xed\xa0\x80") == U"\ufffd\ufffd\ufffd");
    CHECK(utf8_code_points("") == U"");
  }
}

TEST_CASE(
    "utf8 - fold_for_ranking strips accents and case, NFC = NFD")  // NOLINT
{
  const auto fold = [](std::string_view s)
  { return fold_for_ranking(utf8_code_points(s)); };
  CHECK(fold("Colb\u00fan") == U"colbun");
  CHECK(fold("COLB\u00daN") == U"colbun");
  CHECK(fold("\u00d1uble") == U"nuble");
  CHECK(fold("Pe\u00f1uelas") == U"penuelas");
  CHECK(fold("Charr\u00faa") == U"charrua");
  CHECK(fold("Los \u00c1ngeles") == U"los angeles");
  CHECK(fold("R\u00edo Malleco") == U"rio malleco");
  CHECK(fold("Ca\u00f1ete") == U"canete");
  CHECK(fold("G\u00fcemes") == U"guemes");
  CHECK(fold("\u00c1\u00c9\u00cd\u00d3\u00da\u00e1\u00e9\u00ed\u00f3\u00fa")
        == U"aeiouaeiou");
  CHECK(fold(nfc_concepcion) == fold(nfd_concepcion));
  CHECK(fold(nfc_concepcion) == U"concepcion");
  // a trailing space is kept: it is a different name
  CHECK(fold("Pe\u00f1uelas ") == U"penuelas ");
  // other scripts are kept as they are
  CHECK(fold("\u03a9") == U"\u03a9");
  CHECK(fold("\u00d7\u00f7") == U"\u00d7\u00f7");
}

TEST_CASE("utf8 - edit distance counts code points, not bytes")  // NOLINT
{
  const auto dist = [](std::string_view a, std::string_view b)
  {
    return code_point_edit_distance(utf8_code_points(a), utf8_code_points(b));
  };
  CHECK(dist("Colbun", "Colb\u00fan") == 1);  // bytes: 2
  CHECK(dist("\u00d1uble", "Nuble") == 1);
  CHECK(dist("Pe\u00f1uelas", "Pe\u00f1uelas ") == 1);
  CHECK(dist(nfc_concepcion, nfd_concepcion) == 2);
  CHECK(dist("", "\u00d1") == 1);
  CHECK(dist("Antuco", "Antuco") == 0);
}

TEST_CASE("utf8 - floor / ceil never split a multibyte character")  // NOLINT
{
  // "Ñuble": Ñ is bytes 0-1
  constexpr std::string_view s = "\u00d1uble";
  CHECK(utf8_floor(s, 0) == 0);
  CHECK(utf8_floor(s, 1) == 0);
  CHECK(utf8_floor(s, 2) == 2);
  CHECK(utf8_floor(s, 99) == s.size());
  CHECK(utf8_ceil(s, 1) == 2);
  CHECK(utf8_ceil(s, 2) == 2);
  CHECK(utf8_ceil(s, 99) == s.size());
  // 4-byte sequence
  constexpr std::string_view e = "a\U0001F600b";
  for (std::size_t p = 2; p <= 4; ++p) {
    CAPTURE(p);
    CHECK(utf8_floor(e, p) == 1);
    CHECK(utf8_ceil(e, p) == 5);
  }
  // every cut of a Spanish name is valid UTF-8 on both sides
  constexpr std::string_view n = "Concepci\u00f3n Ca\u00f1ete \u00c1ngeles";
  for (std::size_t p = 0; p <= n.size(); ++p) {
    CAPTURE(p);
    CHECK(is_valid_utf8_text(n.substr(0, utf8_floor(n, p))));
    CHECK(is_valid_utf8_text(n.substr(utf8_ceil(n, p))));
  }
}

TEST_CASE("utf8 - closest_names ranks Spanish names")  // NOLINT
{
  const std::array<std::string_view, 12> names {
      "Pehuenche",
      "COLB\u00daN",
      "Antuco",
      "Colb\u00fan",
      "Pangue",
      "\u00d1uble",
      "Maitencillo",
      "Alto Jahuel",
      "Charr\u00faa",
      "Pe\u00f1uelas",
      "Pe\u00f1uelas ",
      nfc_concepcion,
  };

  SUBCASE("unaccented, lower-case and upper-case typos find Colb\u00fan first")
  {
    for (const auto* target :
         {"Colbun", "colb\u00fan", "colbun", "Colbu\u0301n"})
    {
      CAPTURE(target);
      const auto out = closest_names(target, names, 3);
      REQUIRE(out.size() == 3);
      // both case variants fold to "colbun"; the one written closer wins
      CHECK(out[0] == "Colb\u00fan");
      CHECK(out[1] == "COLB\u00daN");
    }
    // the upper-case variant is closer to an upper-case target
    CHECK(closest_names("COLBUN", names, 1).front() == "COLB\u00daN");
  }

  SUBCASE("\u00d1 / N and accents")
  {
    CHECK(closest_names("Nuble", names, 1).front() == "\u00d1uble");
    CHECK(closest_names("nuble", names, 1).front() == "\u00d1uble");
    CHECK(closest_names("Charrua", names, 1).front() == "Charr\u00faa");
    CHECK(closest_names("Concepcio\u0301n", names, 1).front()
          == nfc_concepcion);
  }

  SUBCASE("trailing space: the exact spelling ranks first")
  {
    const auto a = closest_names("Penuelas", names, 2);
    REQUIRE(a.size() == 2);
    CHECK(a[0] == "Pe\u00f1uelas");
    CHECK(a[1] == "Pe\u00f1uelas ");
    CHECK(closest_names("Penuelas ", names, 1).front() == "Pe\u00f1uelas ");
  }

  SUBCASE("whole names, valid UTF-8, deterministic")
  {
    const auto out = closest_names("Colb\xc3", names, names.size());
    CHECK(out.size() == names.size());
    for (const auto n : out) {
      CHECK(is_valid_utf8_text(n));
      CHECK(std::ranges::find(names, n) != names.end());
    }
    CHECK(closest_names("Colb\xc3", names, names.size()) == out);
    CHECK(closest_names("x", names, 0).empty());
    CHECK(closest_names("x", std::span<const std::string_view> {}, 5).empty());
  }
}

TEST_CASE("utf8 - the invalid byte is found at every offset")  // NOLINT
{
  // the ASCII text is scanned in words: every alignment of the bad byte
  // and of a valid multi-byte character before it
  for (std::size_t n = 1; n < 40; ++n) {
    const std::string clean(n, 'a');
    CHECK_FALSE(find_invalid_utf8(clean).has_value());
    for (std::size_t k = 0; k < n; ++k) {
      auto bad = clean;
      bad[k] = '\xff';
      CHECK(find_invalid_utf8(bad).value_or(n) == k);
      auto after = clean;
      after.insert(k, "\u00f1");
      CHECK_FALSE(find_invalid_utf8(after).has_value());
      after.push_back('\xc3');  // truncated at the end
      CHECK(find_invalid_utf8(after).value_or(0) == n + 2);
    }
  }
}
