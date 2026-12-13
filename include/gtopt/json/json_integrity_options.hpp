/**
 * @file      json_integrity_options.hpp
 * @brief     JSON serialization for IntegrityOptions
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <tuple>
#include <utility>

#include <daw/json/daw_json_link.h>
#include <gtopt/integrity_options.hpp>
#include <gtopt/json/json_basic_types.hpp>

namespace daw::json
{
using gtopt::IntegrityOptions;

template<>
struct json_data_contract<IntegrityOptions>
{
  using type = json_member_list<
      json_bool_null<"manifest", OptBool>,
      json_number_null<"fingerprint_level", OptInt>,
      json_bool_null<"deterministic", OptBool>,
      json_string_null<"policy_file", OptName>,
      json_string_null<"policy_signature", OptName>,
      json_string_null<"cut_verify", OptName>,
      json_string_null<"cut_trust_dir", OptName>,
      json_bool_null<"cut_text_output", OptBool>,
      json_bool_null<"cut_parquet_manifest", OptBool>,
      json_bool_null<"cascade_cut_seal", OptBool>,
      json_string_null<"cascade_cut_seal_digest", OptName>,
      json_bool_null<"cut_page_checksum", OptBool>,
      json_string_null<"hot_start_cut_verify", OptName>,
      json_string_null<"hot_start_cut_splice", OptName>,
      json_string_null<"hot_start_cut_phase_map", OptName>,
      json_string_null<"hot_start_cut_state_map", OptName>,
      json_number_null<"hot_start_cut_source_discount_rate", OptReal>,
      json_number_null<"hot_start_cut_pv_offset_hours", OptReal>,
      json_string_null<"hot_start_cut_target_discount", OptName>,
      json_string_null<"security_checks", OptName>,
      json_string_null<"input_verify", OptName>,
      json_string_null<"case_trust_dir", OptName>,
      json_string_null<"case_credential", OptName>,
      json_string_null<"output_cert", OptName>,
      json_string_null<"output_sign_key", OptName>,
      json_string_null<"decrypt_key_file", OptName>,
      json_bool_null<"encrypt_outputs", OptBool>,
      json_array_null<"seal_recipients",
                      gtopt::Array<gtopt::Name>,
                      json_string_no_name<gtopt::Name>>,
      json_string_null<"confidential_audit", OptName>,
      json_string_null<"bidder_keys_dir", OptName>,
      json_bool_null<"require_bidder_signature", OptBool>>;

  static auto to_json_data(IntegrityOptions const& opt)
  {
    return std::forward_as_tuple(opt.manifest,
                                 opt.fingerprint_level,
                                 opt.deterministic,
                                 opt.policy_file,
                                 opt.policy_signature,
                                 opt.cut_verify,
                                 opt.cut_trust_dir,
                                 opt.cut_text_output,
                                 opt.cut_parquet_manifest,
                                 opt.cascade_cut_seal,
                                 opt.cascade_cut_seal_digest,
                                 opt.cut_page_checksum,
                                 opt.hot_start_cut_verify,
                                 opt.hot_start_cut_splice,
                                 opt.hot_start_cut_phase_map,
                                 opt.hot_start_cut_state_map,
                                 opt.hot_start_cut_source_discount_rate,
                                 opt.hot_start_cut_pv_offset_hours,
                                 opt.hot_start_cut_target_discount,
                                 opt.security_checks,
                                 opt.input_verify,
                                 opt.case_trust_dir,
                                 opt.case_credential,
                                 opt.output_cert,
                                 opt.output_sign_key,
                                 opt.decrypt_key_file,
                                 opt.encrypt_outputs,
                                 opt.seal_recipients,
                                 opt.confidential_audit,
                                 opt.bidder_keys_dir,
                                 opt.require_bidder_signature);
  }
};

// Plumbing guard: the member list and the `to_json_data` tuple are
// POSITION-synced; adding an `IntegrityOptions` field without touching
// both (and `IntegrityOptions::json_field_count`) fails here.
static_assert(
    std::tuple_size_v<
        decltype(json_data_contract<IntegrityOptions>::to_json_data(
            std::declval<const IntegrityOptions&>()))>
        == IntegrityOptions::json_field_count,
    "json_integrity_options.hpp: to_json_data tuple size differs from "
    "IntegrityOptions::json_field_count");
}  // namespace daw::json
