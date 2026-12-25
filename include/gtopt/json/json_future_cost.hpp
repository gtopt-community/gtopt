/**
 * @file      json_future_cost.hpp
 * @brief     JSON serialization for FutureCost (FCF / cost-to-go) elements
 * @date      Sun Jun 21 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The enum fields (`sharing`, `mode`, `cut_filter`, `missing_cut_var_mode`,
 * `valuation`)
 * are authored as
 * JSON strings and converted to their typed enums via a custom constructor —
 * the same pattern MonolithicOptions uses.
 */

#pragma once

#include <utility>

#include <daw/json/daw_json_link.h>
#include <gtopt/future_cost.hpp>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_enum_option.hpp>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_write.hpp>

namespace daw::json
{
using gtopt::BoundaryCutFilter;
using gtopt::BoundaryCutSharingMode;
using gtopt::BoundaryCutsMode;
using gtopt::BoundaryCutsValuation;
using gtopt::FutureCost;
using gtopt::MissingCutVarMode;

/// Custom constructor: converts the JSON enum strings → typed enums.
struct FutureCostConstructor
{
  [[nodiscard]] FutureCost operator()(Uid uid,
                                      Name name,
                                      OptActive active,
                                      OptName description,
                                      OptName cuts_file,
                                      OptReal scale_alpha,
                                      OptBool mean_shift,
                                      OptBool single_cut_equality,
                                      OptName sharing_str,
                                      OptName mode_str,
                                      OptInt iteration_limit,
                                      OptName missing_cut_var_mode_str,
                                      OptName valuation_str,
                                      OptBool use_user_alpha,
                                      OptUid user_alpha_uid,
                                      OptName cut_splice,
                                      OptReal cut_scale,
                                      OptName cut_phase_map,
                                      OptName cut_state_map,
                                      OptReal cut_source_discount_rate,
                                      OptReal cut_pv_offset_hours,
                                      OptName cut_missing_state,
                                      OptName cut_target_discount,
                                      OptBool load_feasibility_cuts,
                                      OptName cut_filter_str) const
  {
    FutureCost fc {
        .uid = uid,
        .name = std::move(name),
        .active = active,
        .description = std::move(description),
        .cuts_file = std::move(cuts_file),
        .scale_alpha = scale_alpha,
        .mean_shift = mean_shift,
        .single_cut_equality = single_cut_equality,
        .iteration_limit = iteration_limit,
        .use_user_alpha = use_user_alpha,
        .user_alpha_uid = user_alpha_uid,
        .cut_splice = std::move(cut_splice),
        .cut_scale = cut_scale,
        .cut_phase_map = std::move(cut_phase_map),
        .cut_state_map = std::move(cut_state_map),
        .cut_source_discount_rate = cut_source_discount_rate,
        .cut_pv_offset_hours = cut_pv_offset_hours,
        .cut_missing_state = std::move(cut_missing_state),
        .cut_target_discount = std::move(cut_target_discount),
        .load_feasibility_cuts = load_feasibility_cuts,
    };
    if (sharing_str) {
      fc.sharing =
          gtopt::require_enum<BoundaryCutSharingMode>("sharing", *sharing_str);
    }
    if (mode_str) {
      fc.mode = gtopt::require_enum<BoundaryCutsMode>("mode", *mode_str);
    }
    if (missing_cut_var_mode_str) {
      fc.missing_cut_var_mode = gtopt::require_enum<MissingCutVarMode>(
          "missing_cut_var_mode", *missing_cut_var_mode_str);
    }
    if (cut_filter_str) {
      fc.cut_filter =
          gtopt::require_enum<BoundaryCutFilter>("cut_filter", *cut_filter_str);
    }
    if (valuation_str) {
      fc.valuation = gtopt::require_enum<BoundaryCutsValuation>("valuation",
                                                                *valuation_str);
    }
    return fc;
  }
};

template<>
struct json_data_contract<FutureCost>
{
  using constructor_t = FutureCostConstructor;

  using type =
      json_member_list<json_number<"uid", Uid>,
                       json_string<"name", Name>,
                       json_variant_null<"active", OptActive, jvtl_Active>,
                       json_string_null<"description", OptName>,
                       json_string_null<"cuts_file", OptName>,
                       json_number_null<"scale_alpha", OptReal>,
                       json_bool_null<"mean_shift", OptBool>,
                       json_bool_null<"single_cut_equality", OptBool>,
                       json_string_null<"sharing", OptName>,
                       json_string_null<"mode", OptName>,
                       json_number_null<"iteration_limit", OptInt>,
                       json_string_null<"missing_cut_var_mode", OptName>,
                       json_string_null<"valuation", OptName>,
                       json_bool_null<"use_user_alpha", OptBool>,
                       json_number_null<"user_alpha_uid", OptUid>,
                       json_string_null<"cut_splice", OptName>,
                       json_number_null<"cut_scale", OptReal>,
                       json_string_null<"cut_phase_map", OptName>,
                       json_string_null<"cut_state_map", OptName>,
                       json_number_null<"cut_source_discount_rate", OptReal>,
                       json_number_null<"cut_pv_offset_hours", OptReal>,
                       json_string_null<"cut_missing_state", OptName>,
                       json_string_null<"cut_target_discount", OptName>,
                       json_bool_null<"load_feasibility_cuts", OptBool>,
                       json_string_null<"cut_filter", OptName>>;

  static auto to_json_data(FutureCost const& fc)
  {
    return gtopt::json_tuple(fc.uid,
                             fc.name,
                             fc.active,
                             fc.description,
                             fc.cuts_file,
                             fc.scale_alpha,
                             fc.mean_shift,
                             fc.single_cut_equality,
                             detail::enum_to_opt_name(fc.sharing),
                             detail::enum_to_opt_name(fc.mode),
                             fc.iteration_limit,
                             detail::enum_to_opt_name(fc.missing_cut_var_mode),
                             detail::enum_to_opt_name(fc.valuation),
                             fc.use_user_alpha,
                             fc.user_alpha_uid,
                             fc.cut_splice,
                             fc.cut_scale,
                             fc.cut_phase_map,
                             fc.cut_state_map,
                             fc.cut_source_discount_rate,
                             fc.cut_pv_offset_hours,
                             fc.cut_missing_state,
                             fc.cut_target_discount,
                             fc.load_feasibility_cuts,
                             detail::enum_to_opt_name(fc.cut_filter));
  }
};

}  // namespace daw::json
