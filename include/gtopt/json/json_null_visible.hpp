/**
 * @file      json_null_visible.hpp
 * @brief     A nullable member that is always written (`null` when empty)
 * @date      2026-12-05
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * daw_json_link 3.31 ignores `JsonNullable::NullVisible` when it
 * serialises a member list: an empty `std::optional` member is always
 * left out (`to_json_str` in `impl/to_daw_json_string.h` returns before
 * looking at the policy).  `json_null_visible<"name", T>` keeps the key
 * and writes `null` instead, for documents whose readers expect every
 * key to be present.
 *
 * It is a literal `json_custom` member whose text is produced by
 * `daw::json::to_json` of the `std::optional<T>` (`null`, or the value
 * as daw writes it), so no JSON is built by hand.  A class `T` is written
 * compact, on one line.  WRITE-ONLY: daw's literal custom parser rejects
 * `null`, an object and a missing key, so a document read back by gtopt
 * must not use it (read such a file by member path, or with a separate
 * read contract).
 */

#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_write.hpp>

namespace gtopt::json_null_visible_detail
{

/// Required by `json_custom`; only reached by a parse (write-only, see
/// the file comment).
template<typename T>
struct FromJson
{
  [[nodiscard]] std::optional<T> operator()() const { return std::nullopt; }

  [[nodiscard]] std::optional<T> operator()(std::string_view text) const
  {
    return daw::json::from_json<std::optional<T>>(text);
  }
};

template<typename T>
struct ToJson
{
  [[nodiscard]] std::string operator()(const std::optional<T>& value) const
  {
    return to_json_text(value, "JSON output");
  }
};

}  // namespace gtopt::json_null_visible_detail

namespace gtopt
{

/// Member @p Name of type `std::optional<T>`, written as `null` when
/// empty (daw 3.31 drops empty nullable members, `NullVisible` or not).
template<JSONNAMETYPE Name, typename T>
using json_null_visible =
    daw::json::json_custom<Name,
                           std::optional<T>,
                           json_null_visible_detail::FromJson<T>,
                           json_null_visible_detail::ToJson<T>,
                           daw::json::options::json_custom_opt(
                               daw::json::options::JsonCustomTypes::Literal)>;

}  // namespace gtopt
