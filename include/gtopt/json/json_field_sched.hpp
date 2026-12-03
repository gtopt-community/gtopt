/**
 * @file      json_field_sched.hpp
 * @brief     JSON serialization for FieldSched variant types
 * @date      Sat Mar 22 06:53:09 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module provides daw::json variant type lists for FieldSched types,
 * enabling JSON serialization of scalar, array, or file-based schedules.
 */

#pragma once

#include <cstddef>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/cycle_close.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/json/json_basic_types.hpp>

namespace daw::json
{

using FileSched = gtopt::FileSched;

template<typename Type>
using Array = gtopt::Array<Type>;

using gtopt::OptRealFieldSched;
using gtopt::RealFieldSched;
using jvtl_RealFieldSched =
    json_variant_type_list<Real,
                           json_link_no_name<std::vector<Real>>,
                           FileSched>;

using gtopt::IntFieldSched;
using gtopt::OptIntFieldSched;
using jvtl_IntFieldSched =
    json_variant_type_list<Int, json_link_no_name<std::vector<Int>>, FileSched>;

using gtopt::IntBoolFieldSched;
using gtopt::OptIntBoolFieldSched;
using jvtl_IntBoolFieldSched =
    json_variant_type_list<IntBool,
                           json_link_no_name<std::vector<IntBool>>,
                           FileSched>;

using gtopt::Active;
using gtopt::OptActive;
using jvtl_Active = jvtl_IntBoolFieldSched;

// `cycle_close` (cycle_close.hpp): one name for every stage, or one name
// per active stage.
using gtopt::CycleCloseSched;
using gtopt::OptCycleCloseSched;
using jvtl_CycleCloseSched =
    json_variant_type_list<gtopt::Name,
                           json_link_no_name<std::vector<gtopt::Name>>>;

using gtopt::OptSTBRealFieldSched;
using gtopt::OptTBRealFieldSched;
using gtopt::OptTRealFieldSched;
using gtopt::STBRealFieldSched;
using gtopt::TBRealFieldSched;
using gtopt::TRealFieldSched;

using jvtl_RealFieldSched1 = jvtl_RealFieldSched;

using jvtl_RealFieldSched2 =
    json_variant_type_list<Real,
                           json_link_no_name<std::vector<std::vector<Real>>>,
                           FileSched>;

using jvtl_RealFieldSched3 = json_variant_type_list<
    Real,
    json_link_no_name<std::vector<std::vector<std::vector<Real>>>>,
    FileSched>;

using jvtl_TBRealFieldSched = jvtl_RealFieldSched2;
using jvtl_STBRealFieldSched = jvtl_RealFieldSched3;
using jvtl_TRealFieldSched = jvtl_RealFieldSched1;

// ─── Scenario-optional TB schedule (`OptTBSTBRealFieldSched`) ─────────────
//
// daw::json picks a variant alternative by the JSON value kind, so the
// 2-D `[stage][block]` and the 3-D `[scenario][stage][block]` arrays
// cannot be two alternatives of one variant.  The array is parsed as a
// list of rows whose cells are either numbers (2-D) or number arrays
// (3-D) and converted by `TBSTBFieldSchedFromJson`; serialisation goes
// back through `to_tbstb_json` so both shapes round-trip exactly.

using gtopt::OptTBSTBRealFieldSched;
using gtopt::TBSTBRealFieldSched;

/// One cell of a parsed row: a block value (2-D input) or the block list
/// of one stage (3-D input).
using TBSTBJsonCell = std::variant<Real, std::vector<Real>>;
using TBSTBJsonArray = std::vector<std::vector<TBSTBJsonCell>>;
using TBSTBJsonSched = std::variant<Real, TBSTBJsonArray, FileSched>;
using OptTBSTBJsonSched = std::optional<TBSTBJsonSched>;

using jvtl_TBSTBJsonCell =
    json_variant_type_list<Real, json_link_no_name<std::vector<Real>>>;
using jvtl_TBSTBRealFieldSched = json_variant_type_list<
    Real,
    json_array_no_name<json_array_no_name<
        json_variant_no_name<TBSTBJsonCell, jvtl_TBSTBJsonCell>>>,
    FileSched>;

/// Convert the parsed JSON form into the data-model variant.  A row list
/// whose cells are all numbers is the 2-D TB array; one whose cells are
/// all arrays is the 3-D STB array.  Mixing both is rejected.
[[nodiscard]] inline auto tbstb_from_json(TBSTBJsonSched&& value)
    -> TBSTBRealFieldSched
{
  if (auto* v = std::get_if<Real>(&value)) {
    return *v;
  }
  if (auto* v = std::get_if<FileSched>(&value)) {
    return std::move(*v);
  }
  auto& rows = std::get<TBSTBJsonArray>(value);
  std::size_t n_num = 0;
  std::size_t n_arr = 0;
  for (const auto& row : rows) {
    for (const auto& cell : row) {
      (std::holds_alternative<Real>(cell) ? n_num : n_arr) += 1;
    }
  }
  if (n_num > 0 && n_arr > 0) {
    throw std::invalid_argument(
        "scenario-indexed schedule: the inline array mixes numbers and "
        "arrays at the same depth — use either [stage][block] (2-D) or "
        "[scenario][stage][block] (3-D)");
  }
  if (n_arr == 0) {
    std::vector<std::vector<Real>> tb;
    tb.reserve(rows.size());
    for (const auto& row : rows) {
      auto& out = tb.emplace_back();
      out.reserve(row.size());
      for (const auto& cell : row) {
        out.push_back(std::get<Real>(cell));
      }
    }
    return tb;
  }
  std::vector<std::vector<std::vector<Real>>> stb;
  stb.reserve(rows.size());
  for (auto& row : rows) {
    auto& out = stb.emplace_back();
    out.reserve(row.size());
    for (auto& cell : row) {
      out.push_back(std::move(std::get<std::vector<Real>>(cell)));
    }
  }
  return stb;
}

/// Inverse of `tbstb_from_json` (used by `to_json_data`).
[[nodiscard]] inline auto to_tbstb_json(const OptTBSTBRealFieldSched& sched)
    -> OptTBSTBJsonSched
{
  if (!sched.has_value()) {
    return std::nullopt;
  }
  return std::visit(
      []<typename U>(const U& v) -> TBSTBJsonSched
      {
        if constexpr (std::is_same_v<U, Real> || std::is_same_v<U, FileSched>) {
          return v;
        } else {
          TBSTBJsonArray rows;
          rows.reserve(v.size());
          for (const auto& row : v) {
            auto& out = rows.emplace_back();
            out.reserve(row.size());
            for (const auto& cell : row) {
              out.emplace_back(cell);
            }
          }
          return rows;
        }
      },
      *sched);
}

/// daw nullable constructor: `null` / missing -> nullopt, otherwise the
/// converted value.
struct TBSTBFieldSchedFromJson
{
  [[nodiscard]] auto operator()() const -> OptTBSTBRealFieldSched
  {
    return std::nullopt;
  }
  [[nodiscard]] auto operator()(concepts::construct_nullable_with_empty_t) const
      -> OptTBSTBRealFieldSched
  {
    return std::nullopt;
  }
  [[nodiscard]] auto operator()(TBSTBJsonSched value) const
      -> OptTBSTBRealFieldSched
  {
    return tbstb_from_json(std::move(value));
  }
};

/// Nullable JSON member for an `OptTBSTBRealFieldSched` field.  The
/// matching `to_json_data` entry must be `to_tbstb_json(field)`.
template<JSONNAMETYPE Name>
using json_tbstb_null = json_nullable<
    Name,
    OptTBSTBRealFieldSched,
    json_variant_no_name<TBSTBJsonSched, jvtl_TBSTBRealFieldSched>,
    JsonNullable::Nullable,
    TBSTBFieldSchedFromJson>;

using gtopt::OptTBIntBoolFieldSched;
using gtopt::TBIntBoolFieldSched;
using jvtl_IntBoolFieldSched2 =
    json_variant_type_list<IntBool,
                           json_link_no_name<std::vector<std::vector<IntBool>>>,
                           FileSched>;
using jvtl_TBIntBoolFieldSched = jvtl_IntBoolFieldSched2;

using gtopt::OptSTBIntBoolFieldSched;
using gtopt::STBIntBoolFieldSched;
using jvtl_IntBoolFieldSched3 = json_variant_type_list<
    IntBool,
    json_link_no_name<std::vector<std::vector<std::vector<IntBool>>>>,
    FileSched>;
using jvtl_STBIntBoolFieldSched = jvtl_IntBoolFieldSched3;

// Uid-valued per-(stage, block) schedule (see field_sched.hpp).  Uid is
// a strong-type alias for `int32_t`, so the scalar arm is JSON-distinct
// from both the inline matrix (array) and FileSched (string).
using gtopt::OptTBUidFieldSched;
using gtopt::OptTBUidSched;
using gtopt::TBUidFieldSched;
using gtopt::TBUidSched;
using jvtl_UidFieldSched2 =
    json_variant_type_list<Uid,
                           json_link_no_name<std::vector<std::vector<Uid>>>,
                           FileSched>;
using jvtl_TBUidFieldSched = jvtl_UidFieldSched2;

}  // namespace daw::json
