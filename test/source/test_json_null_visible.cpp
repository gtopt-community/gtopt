// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_json_null_visible.cpp
 * @brief     json_null_visible: an empty optional member is written `null`
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * daw_json_link 3.31 drops an empty nullable member even with
 * `JsonNullable::NullVisible` (the reason `level_summary.json` lost its
 * `"inherited_cuts": null`).  These tests pin both the daw behaviour the
 * alias works around and the alias itself.
 */

#include <optional>
#include <string>
#include <tuple>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/json/json_null_visible.hpp>

namespace gtopt_jnv_test
{
namespace
{

struct JnvInner
{
  int a {};
  std::optional<double> f {};
};

struct JnvDoc
{
  std::optional<double> x {};
  std::optional<JnvInner> inner {};
  std::optional<double> plain {};
};

struct JnvDawOnly
{
  std::optional<JnvInner> inner {};
};

struct JnvScalar
{
  std::optional<double> x {};
  std::optional<bool> b {};
};

}  // namespace
}  // namespace gtopt_jnv_test

namespace daw::json
{

template<>
struct json_data_contract<gtopt_jnv_test::JnvInner>
{
  using type = json_member_list<json_link<"a", int>,
                                gtopt::json_null_visible<"f", double>>;

  [[nodiscard]] static auto to_json_data(gtopt_jnv_test::JnvInner const& v)
  {
    return std::forward_as_tuple(v.a, v.f);
  }
};

template<>
struct json_data_contract<gtopt_jnv_test::JnvDoc>
{
  using type = json_member_list<
      gtopt::json_null_visible<"x", double>,
      gtopt::json_null_visible<"inner", gtopt_jnv_test::JnvInner>,
      json_link<"plain", std::optional<double>>>;

  [[nodiscard]] static auto to_json_data(gtopt_jnv_test::JnvDoc const& v)
  {
    return std::forward_as_tuple(v.x, v.inner, v.plain);
  }
};

template<>
struct json_data_contract<gtopt_jnv_test::JnvDawOnly>
{
  using type =
      json_member_list<json_class_null<"inner",
                                       std::optional<gtopt_jnv_test::JnvInner>,
                                       JsonNullable::NullVisible>>;

  [[nodiscard]] static auto to_json_data(gtopt_jnv_test::JnvDawOnly const& v)
  {
    return std::forward_as_tuple(v.inner);
  }
};

template<>
struct json_data_contract<gtopt_jnv_test::JnvScalar>
{
  using type = json_member_list<gtopt::json_null_visible<"x", double>,
                                gtopt::json_null_visible<"b", bool>>;

  [[nodiscard]] static auto to_json_data(gtopt_jnv_test::JnvScalar const& v)
  {
    return std::forward_as_tuple(v.x, v.b);
  }
};

}  // namespace daw::json

using namespace gtopt_jnv_test;

TEST_CASE("json_null_visible writes null for an empty optional")  // NOLINT
{
  namespace opts = daw::json::options;
  const auto pretty = opts::output_flags<opts::SerializationFormat::Pretty,
                                         opts::IndentationType::Space2>;

  SUBCASE("empty: the keys stay, with null; a plain optional is dropped")
  {
    const auto json = daw::json::to_json(JnvDoc {}, pretty);
    CHECK(json.contains("\"x\": null"));
    CHECK(json.contains("\"inner\": null"));
    CHECK_FALSE(json.contains("\"plain\""));
    // valid JSON: the members read back as null
    CHECK_FALSE(daw::json::from_json<std::optional<double>>(json, "x"));
  }

  SUBCASE("engaged: the values, a nested null kept")
  {
    const JnvDoc doc {
        .x = 1.25,
        .inner = JnvInner {.a = 3, .f = std::nullopt},
        .plain = 2.5,
    };
    const auto json = daw::json::to_json(doc, pretty);
    CHECK(daw::json::from_json<double>(json, "x") == doctest::Approx(1.25));
    CHECK(daw::json::from_json<int>(json, "inner.a") == 3);
    CHECK(json.contains("\"f\":null"));
    CHECK(daw::json::from_json<double>(json, "plain") == doctest::Approx(2.5));
  }

  SUBCASE("daw 3.31 alone drops a NullVisible member (the workaround)")
  {
    // If this starts to fail, daw honours NullVisible again and the
    // alias can go back to json_*_null<..., JsonNullable::NullVisible>.
    const auto json = daw::json::to_json(JnvDawOnly {});
    CHECK_FALSE(json.contains("inner"));
  }

  SUBCASE("a scalar document reads back by member path")
  {
    const auto engaged = daw::json::to_json(JnvScalar {.x = -0.5, .b = true});
    CHECK(daw::json::from_json<double>(engaged, "x") == doctest::Approx(-0.5));
    CHECK(daw::json::from_json<bool>(engaged, "b"));
    const auto empty = daw::json::to_json(JnvScalar {});
    CHECK_FALSE(daw::json::from_json<std::optional<double>>(empty, "x"));
    CHECK_FALSE(daw::json::from_json<std::optional<bool>>(empty, "b"));
    CHECK(empty.contains("\"b\":null"));
  }
}
