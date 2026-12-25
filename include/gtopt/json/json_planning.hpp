/**
 * @file      json_planning.hpp
 * @brief     JSON serialization/deserialization for the Planning class
 * @date      Wed Mar 19 22:42:24 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module provides JSON data contract definitions for the Planning
 * class, enabling serialization and deserialization of planning objects.
 */

#pragma once

#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_options.hpp>
#include <gtopt/json/json_simulation.hpp>
#include <gtopt/json/json_system.hpp>
#include <gtopt/planning.hpp>

namespace daw::json
{

using gtopt::ElementOriginRecord;
using gtopt::HourBlockEntry;
using gtopt::Planning;
using gtopt::PlanningOptions;

template<>
struct json_data_contract<HourBlockEntry>
{
  using type = json_member_list<json_number<"hour", Uid>,
                                json_number<"stage", Uid>,
                                json_number<"block", Uid>>;

  [[nodiscard]] constexpr static auto to_json_data(HourBlockEntry const& entry)
  {
    return std::forward_as_tuple(entry.hour, entry.stage, entry.block);
  }
};

template<>
struct json_data_contract<gtopt::Provenance>
{
  using type = json_member_list<json_string_null<"manifest_id", OptName>,
                                json_string_null<"model_input_hash", OptName>,
                                json_string_null<"gtopt_version", OptName>,
                                json_string_null<"created_at", OptName>>;

  [[nodiscard]] constexpr static auto to_json_data(gtopt::Provenance const& p)
  {
    return std::forward_as_tuple(
        p.manifest_id, p.model_input_hash, p.gtopt_version, p.created_at);
  }
};

template<>
struct json_data_contract<ElementOriginRecord>
{
  using type =
      json_member_list<json_string<"array", Name>,
                       json_number_null<"uid", OptUid>,
                       json_string_null<"name", OptName>,
                       json_array_null<"files", std::vector<Name>, Name>>;

  [[nodiscard]] constexpr static auto to_json_data(ElementOriginRecord const& r)
  {
    return std::forward_as_tuple(r.array, r.uid, r.name, r.files);
  }
};

template<>
struct json_data_contract<Planning>
{
  using type = json_member_list<
      json_class_null<"options", PlanningOptions>,
      json_class_null<"simulation", Simulation>,
      json_class_null<"system", System>,
      json_array_null<"hour_block_map",
                      std::optional<gtopt::Array<HourBlockEntry>>,
                      HourBlockEntry>,
      json_class_null<"provenance", std::optional<gtopt::Provenance>>,
      json_array_null<"element_origins",
                      std::optional<gtopt::Array<ElementOriginRecord>>,
                      ElementOriginRecord>>;

  [[nodiscard]] constexpr static auto to_json_data(Planning const& planning)
  {
    return std::forward_as_tuple(planning.options,
                                 planning.simulation,
                                 planning.system,
                                 planning.hour_block_map,
                                 planning.provenance,
                                 planning.element_origins);
  }
};
}  // namespace daw::json
