/**
 * @file      json_right_bound_rule.hpp
 * @brief     JSON serialization for RightBoundRule and RightBoundSegment
 * @date      Tue Apr  1 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * All fields are nullable in JSON (missing ≡ use C++ default).
 * A custom constructor_t converts the nullable parse results back to
 * non-optional RightBoundRule members via value_or().
 */

#pragma once

#include <optional>
#include <string>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <gtopt/enum_option.hpp>
#include <gtopt/json/json_single_id.hpp>
#include <gtopt/json/json_write.hpp>
#include <gtopt/right_bound_rule.hpp>

namespace daw::json
{
using gtopt::BoundRuleAxis;
using gtopt::InflowAggregate;
using gtopt::MonthType;
using gtopt::OptName;
using gtopt::RightBoundRule;
using gtopt::RightBoundSegment;
using gtopt::RuleCombine;

/// Constructs RightBoundSegment, converting the optional `months` names.
struct RightBoundSegmentConstructor
{
  RightBoundSegment operator()(
      Real volume,
      Real slope,
      Real constant,
      std::optional<std::vector<std::string>> months_str) const
  {
    RightBoundSegment seg {
        .volume = volume,
        .slope = slope,
        .constant = constant,
    };
    if (months_str.has_value()) {
      seg.months.reserve(months_str->size());
      for (const auto& m : *months_str) {
        seg.months.push_back(gtopt::require_enum<MonthType>("months", m));
      }
    }
    return seg;
  }
};

template<>
struct json_data_contract<RightBoundSegment>
{
  using constructor_t = RightBoundSegmentConstructor;

  using type =
      json_member_list<json_number<"volume", Real>,
                       json_number<"slope", Real>,
                       json_number<"constant", Real>,
                       json_array_null<"months",
                                       std::optional<std::vector<std::string>>,
                                       std::string>>;

  static auto to_json_data(RightBoundSegment const& seg)
  {
    // `months` only when set, so every legacy segment round-trips
    // byte-identically.
    std::optional<std::vector<std::string>> months;
    if (!seg.months.empty()) {
      months.emplace();
      months->reserve(seg.months.size());
      for (const auto m : seg.months) {
        months->emplace_back(gtopt::enum_name(m));
      }
    }
    return std::make_tuple(seg.volume, seg.slope, seg.constant, months);
  }
};

/// Constructs RightBoundRule from nullable JSON fields, applying defaults.
struct RightBoundRuleConstructor
{
  RightBoundRule operator()(
      const OptSingleId& reservoir,
      std::vector<RightBoundSegment> segments,
      OptReal cap,
      OptReal floor,
      const OptName& axis_str,
      std::optional<gtopt::Array<gtopt::SingleId>> flows,
      const OptName& aggregate_str,
      std::optional<gtopt::Array<gtopt::SingleId>> reservoirs,
      const OptName& combine_str) const
  {
    auto axis = BoundRuleAxis::reservoir_volume;
    if (axis_str.has_value() && !axis_str->empty()) {
      axis = gtopt::require_enum<BoundRuleAxis>("axis", *axis_str);
    }
    auto aggregate = InflowAggregate::block;
    if (aggregate_str.has_value() && !aggregate_str->empty()) {
      aggregate =
          gtopt::require_enum<InflowAggregate>("aggregate", *aggregate_str);
    }
    auto combine = RuleCombine::replace;
    if (combine_str.has_value() && !combine_str->empty()) {
      combine = gtopt::require_enum<RuleCombine>("combine", *combine_str);
    }
    return RightBoundRule {
        .reservoir = reservoir.value_or(gtopt::SingleId {gtopt::unknown_uid}),
        .segments = std::move(segments),
        .cap = cap,
        .floor = floor,
        .axis = axis,
        .flows = std::move(flows).value_or(gtopt::Array<gtopt::SingleId> {}),
        .aggregate = aggregate,
        .reservoirs = std::move(reservoirs),
        .combine = combine,
    };
  }
};

template<>
struct json_data_contract<RightBoundRule>
{
  using constructor_t = RightBoundRuleConstructor;

  using type = json_member_list<
      json_variant_null<"reservoir", OptSingleId, jvtl_SingleId>,
      json_array_null<"segments",
                      std::vector<RightBoundSegment>,
                      RightBoundSegment>,
      json_number_null<"cap", OptReal>,
      json_number_null<"floor", OptReal>,
      json_string_null<"axis", OptName>,
      json_array_null<"flows",
                      std::optional<gtopt::Array<gtopt::SingleId>>,
                      json_variant_no_name<gtopt::SingleId, jvtl_SingleId>>,
      json_string_null<"aggregate", OptName>,
      json_array_null<"reservoirs",
                      std::optional<gtopt::Array<gtopt::SingleId>>,
                      json_variant_no_name<gtopt::SingleId, jvtl_SingleId>>,
      json_string_null<"combine", OptName>>;

  static auto to_json_data(RightBoundRule const& rule)
  {
    // `flows` / `aggregate` only describe the inflow axis: emit them
    // only there so every legacy rule round-trips byte-identically.
    const bool inflow = rule.axis == BoundRuleAxis::inflow;
    return gtopt::json_tuple(
        OptSingleId {rule.reservoir},
        rule.segments,
        rule.cap,
        rule.floor,
        OptName {std::string {gtopt::enum_name(rule.axis)}},
        inflow ? std::optional {rule.flows}
               : std::optional<gtopt::Array<gtopt::SingleId>> {},
        inflow ? OptName {std::string {gtopt::enum_name(rule.aggregate)}}
               : OptName {},
        // Emitted only when set (the multi-reservoir sum form).
        rule.reservoirs,
        // Emitted only off the default `replace`.
        rule.combine != RuleCombine::replace
            ? OptName {std::string {gtopt::enum_name(rule.combine)}}
            : OptName {});
  }
};

}  // namespace daw::json
