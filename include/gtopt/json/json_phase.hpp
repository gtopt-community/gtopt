/**
 * @file      json_phase.hpp
 * @brief     JSON serialization for Phase objects
 * @date      Sun Mar 30 17:33:28 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module provides JSON serialization and deserialization for Phase objects
 * using the daw::json library.
 */

#pragma once

#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/phase.hpp>

namespace daw::json
{
using gtopt::Phase;
using gtopt::Size;

template<>
struct json_data_contract<Phase>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string_null<"name", OptName>,
      json_number_null<"active", OptBool>,
      json_number<"first_stage", Size>,
      json_number<"count_stage", Size>,
      json_bool_null<"continuous", OptBool>,
      json_array_null<"apertures", Array<Uid>, json_number_no_name<Uid>>,
      json_array_null<"aperture_probabilities",
                      Array<Real>,
                      json_number_no_name<Real>>,
      json_string_null<"aperture_system_file", OptName>,
      json_bool_null<"hydro_dependent", OptBool>>;

  [[nodiscard]] constexpr static auto to_json_data(Phase const& phase)
  {
    return std::forward_as_tuple(phase.uid,
                                 phase.name,
                                 phase.active,
                                 phase.first_stage,
                                 phase.count_stage,
                                 phase.continuous,
                                 phase.apertures,
                                 phase.aperture_probabilities,
                                 phase.aperture_system_file,
                                 phase.hydro_dependent);
  }
};
}  // namespace daw::json
