/**
 * @file      json_volume_right.hpp
 * @brief     JSON serialization for VolumeRight objects
 * @date      Tue Apr  1 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_enum_option.hpp>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_right_bound_rule.hpp>
#include <gtopt/json/json_single_id.hpp>
#include <gtopt/json/json_write.hpp>
#include <gtopt/volume_right.hpp>

namespace daw::json
{
using gtopt::MonthType;
using gtopt::VolumeRight;

/// Custom constructor: converts JSON reset_month string → MonthType enum.
struct VolumeRightConstructor
{
  [[nodiscard]] VolumeRight operator()(
      Uid uid,
      Name name,
      OptActive active,
      OptName purpose,
      OptSingleId reservoir,
      OptSingleId right_reservoir,
      OptInt direction,
      OptTBRealFieldSched emin,
      OptTBRealFieldSched emax,
      OptTBRealFieldSched ecost,
      OptName ecost_mode_str,
      OptReal eini,
      OptReal efin,
      OptReal efin_cost,
      OptName efin_mode,
      OptTBRealFieldSched soft_emin,
      OptTBRealFieldSched soft_emin_cost,
      OptTRealFieldSched demand,
      OptTBRealFieldSched fmax,
      OptReal fail_cost,
      OptReal priority,
      OptTBRealFieldSched saving_rate,
      OptBool forfeit,
      OptReal flow_conversion_rate,
      OptBool use_state_variable,
      OptTRealFieldSched annual_standing_loss,
      OptName reset_month_str,
      OptBool reset_monthly,
      OptBool reset_at_start,
      OptReal reset_value,
      OptSingleId reset_debit_right,
      OptName reset_debit_mode_str,
      OptSingleId reset_credit_right,
      std::optional<gtopt::RightBoundRule> bound_rule,
      OptReal energy_equivalent_factor,
      OptName start_set_if,
      OptName start_set,
      OptName start_add,
      OptName start_set_volume,
      OptName start_set_slope) const
  {
    VolumeRight vr;
    vr.uid = uid;
    vr.name = std::move(name);
    vr.active = std::move(active);
    vr.purpose = std::move(purpose);
    vr.reservoir = std::move(reservoir);
    vr.right_reservoir = std::move(right_reservoir);
    vr.direction = direction;
    vr.emin = std::move(emin);
    vr.emax = std::move(emax);
    vr.ecost = std::move(ecost);
    if (ecost_mode_str) {
      vr.ecost_mode = gtopt::require_enum<gtopt::StorageEcostMode>(
          "ecost_mode", *ecost_mode_str);
    }
    vr.eini = eini;
    vr.efin = efin;
    vr.efin_cost = efin_cost;
    vr.efin_mode = std::move(efin_mode);
    vr.soft_emin = std::move(soft_emin);
    vr.soft_emin_cost = std::move(soft_emin_cost);
    vr.demand = std::move(demand);
    vr.fmax = std::move(fmax);
    vr.fail_cost = fail_cost;
    vr.priority = priority;
    vr.saving_rate = std::move(saving_rate);
    vr.forfeit = forfeit;
    vr.flow_conversion_rate = flow_conversion_rate;
    vr.use_state_variable = use_state_variable;
    vr.annual_standing_loss = std::move(annual_standing_loss);
    if (reset_month_str) {
      vr.reset_month =
          gtopt::require_enum<MonthType>("reset_month", *reset_month_str);
    }
    vr.reset_monthly = reset_monthly;
    vr.reset_at_start = reset_at_start;
    vr.reset_value = reset_value;
    vr.reset_debit_right = std::move(reset_debit_right);
    if (reset_debit_mode_str) {
      vr.reset_debit_mode = gtopt::require_enum<gtopt::ResetDebitMode>(
          "reset_debit_mode", *reset_debit_mode_str);
    }
    vr.reset_credit_right = std::move(reset_credit_right);
    vr.bound_rule = std::move(bound_rule);
    vr.energy_equivalent_factor = energy_equivalent_factor;
    vr.start_set_if = std::move(start_set_if);
    vr.start_set = std::move(start_set);
    vr.start_add = std::move(start_add);
    vr.start_set_volume = std::move(start_set_volume);
    vr.start_set_slope = std::move(start_set_slope);
    return vr;
  }
};

template<>
struct json_data_contract<VolumeRight>
{
  using constructor_t = VolumeRightConstructor;

  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"purpose", OptName>,
      json_variant_null<"reservoir", OptSingleId, jvtl_SingleId>,
      json_variant_null<"right_reservoir", OptSingleId, jvtl_SingleId>,
      json_number_null<"direction", OptInt>,
      json_variant_null<"emin", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"emax", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"ecost", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_string_null<"ecost_mode", OptName>,
      json_number_null<"eini", OptReal>,
      json_number_null<"efin", OptReal>,
      json_number_null<"efin_cost", OptReal>,
      json_string_null<"efin_mode", OptName>,
      json_variant_null<"soft_emin",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_variant_null<"soft_emin_cost",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_variant_null<"demand", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"fmax", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_number_null<"fail_cost", OptReal>,
      json_number_null<"priority", OptReal>,
      json_variant_null<"saving_rate",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_bool_null<"forfeit", OptBool>,
      json_number_null<"flow_conversion_rate", OptReal>,
      json_bool_null<"use_state_variable", OptBool>,
      json_variant_null<"annual_standing_loss",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_string_null<"reset_month", OptName>,
      json_bool_null<"reset_monthly", OptBool>,
      json_bool_null<"reset_at_start", OptBool>,
      json_number_null<"reset_value", OptReal>,
      json_variant_null<"reset_debit_right", OptSingleId, jvtl_SingleId>,
      json_string_null<"reset_debit_mode", OptName>,
      json_variant_null<"reset_credit_right", OptSingleId, jvtl_SingleId>,
      json_class_null<"bound_rule", std::optional<RightBoundRule>>,
      json_number_null<"energy_equivalent_factor", OptReal>,
      json_string_null<"start_set_if", OptName>,
      json_string_null<"start_set", OptName>,
      json_string_null<"start_add", OptName>,
      json_string_null<"start_set_volume", OptName>,
      json_string_null<"start_set_slope", OptName>>;

  constexpr static auto to_json_data(VolumeRight const& vr)
  {
    return gtopt::json_tuple(vr.uid,
                             vr.name,
                             vr.active,
                             vr.purpose,
                             vr.reservoir,
                             vr.right_reservoir,
                             vr.direction,
                             vr.emin,
                             vr.emax,
                             vr.ecost,
                             detail::enum_to_opt_name(vr.ecost_mode),
                             vr.eini,
                             vr.efin,
                             vr.efin_cost,
                             vr.efin_mode,
                             vr.soft_emin,
                             vr.soft_emin_cost,
                             vr.demand,
                             vr.fmax,
                             vr.fail_cost,
                             vr.priority,
                             vr.saving_rate,
                             vr.forfeit,
                             vr.flow_conversion_rate,
                             vr.use_state_variable,
                             vr.annual_standing_loss,
                             detail::enum_to_opt_name(vr.reset_month),
                             vr.reset_monthly,
                             vr.reset_at_start,
                             vr.reset_value,
                             vr.reset_debit_right,
                             detail::enum_to_opt_name(vr.reset_debit_mode),
                             vr.reset_credit_right,
                             vr.bound_rule,
                             vr.energy_equivalent_factor,
                             vr.start_set_if,
                             vr.start_set,
                             vr.start_add,
                             vr.start_set_volume,
                             vr.start_set_slope);
  }
};
}  // namespace daw::json
