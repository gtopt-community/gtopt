/**
 * @file      json_emission_source.hpp
 * @brief     JSON serialization for EmissionSource
 * @date      2026-05-18
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Canonical top-level form (every field explicit):
 * ```json
 * {"uid": 1, "name": "ngcc_co2",
 *  "generator": "ngcc_la", "zone": "global_co2", "emission": "co2",
 *  "rate": 0.4,           // combustion (TTW) tons / MWh
 *  "upstream_rate": 0.05  // optional well-to-tank (WTT) tons / MWh
 * }
 * ```
 *
 * Inline-on-generator shorthand (`Generator.emissions[]`): omits
 * `uid` / `name` / `generator`, which are auto-filled at parse time
 * by `System::expand_emission_sources()`.
 */

#pragma once

#include <optional>
#include <tuple>
#include <utility>

#include <gtopt/emission_source.hpp>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_single_id.hpp>

namespace daw::json
{
using gtopt::EmissionSource;

/// Custom constructor: a missing / null `uid` is `unknown_uid`, so
/// `System::expand_emission_sources()` assigns a fresh uid.  (A
/// non-optional `Uid` member would default to 0, which the expansion kept
/// as the uid of the first inline source, and which the writer then
/// emitted as `null`.)
struct EmissionSourceConstructor
{
  [[nodiscard]] EmissionSource operator()(
      OptUid uid,
      Name name,
      OptActive active,
      OptSingleId generator,
      SingleId zone,
      SingleId emission,
      OptTRealFieldSched rate,
      OptTRealFieldSched upstream_rate,
      OptTRealFieldSched fuel_rate,
      OptTRealFieldSched upstream_fuel_rate,
      OptSingleId diesel_generator_link,
      OptSingleId fuel_oil_generator_link,
      OptSingleId coal_generator_link,
      OptSingleId firewood_generator_link) const
  {
    EmissionSource s;
    s.uid = uid.value_or(gtopt::unknown_uid);
    s.name = std::move(name);
    s.active = std::move(active);
    s.generator = std::move(generator);
    s.zone = std::move(zone);
    s.emission = std::move(emission);
    s.rate = std::move(rate);
    s.upstream_rate = std::move(upstream_rate);
    s.fuel_rate = std::move(fuel_rate);
    s.upstream_fuel_rate = std::move(upstream_fuel_rate);
    s.diesel_generator_link = std::move(diesel_generator_link);
    s.fuel_oil_generator_link = std::move(fuel_oil_generator_link);
    s.coal_generator_link = std::move(coal_generator_link);
    s.firewood_generator_link = std::move(firewood_generator_link);
    return s;
  }
};

template<>
struct json_data_contract<EmissionSource>
{
  using constructor_t = EmissionSourceConstructor;

  // `uid`, `name`, and `generator` are nullable because the inline
  // form on `Generator.emissions[]` omits them — `expand_emission_sources()`
  // stamps them at parse time.  `zone` and `emission` are required
  // (they identify which zone-balance and which pollutant the source
  // contributes to).  The uid is written as a number whenever it is
  // set (0 included); only `unknown_uid` is written as `null`.
  using type = json_member_list<
      json_number_null<"uid", OptUid>,
      json_string_null<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_variant_null<"generator", OptSingleId, jvtl_SingleId>,
      json_variant<"zone", SingleId>,
      json_variant<"emission", SingleId>,
      json_variant_null<"rate", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"upstream_rate",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"fuel_rate", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"upstream_fuel_rate",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"diesel_generator_link", OptSingleId, jvtl_SingleId>,
      json_variant_null<"fuel_oil_generator_link", OptSingleId, jvtl_SingleId>,
      json_variant_null<"coal_generator_link", OptSingleId, jvtl_SingleId>,
      json_variant_null<"firewood_generator_link", OptSingleId, jvtl_SingleId>>;

  static auto to_json_data(EmissionSource const& s)
  {
    // The uid by value (0 is a valid uid, unknown_uid is null), the rest
    // by reference.
    return std::tuple_cat(
        std::make_tuple(s.uid == gtopt::unknown_uid ? OptUid {}
                                                    : OptUid {s.uid}),
        std::forward_as_tuple(s.name,
                              s.active,
                              s.generator,
                              s.zone,
                              s.emission,
                              s.rate,
                              s.upstream_rate,
                              s.fuel_rate,
                              s.upstream_fuel_rate,
                              s.diesel_generator_link,
                              s.fuel_oil_generator_link,
                              s.coal_generator_link,
                              s.firewood_generator_link));
  }
};

}  // namespace daw::json
