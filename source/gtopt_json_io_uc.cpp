/**
 * @file      gtopt_json_io_uc.cpp
 * @brief     User constraint loading (split from gtopt_json_io.cpp)
 * @date      2026-04-09
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Contains load_user_constraints() — uses from_json<vector<UserConstraint>>
 * and PamplParser.  Lighter than the other TUs since it doesn't need
 * from_json<Planning>.
 */

#include <algorithm>
#include <expected>
#include <filesystem>
#include <format>
#include <limits>
#include <string>
#include <vector>

#include <gtopt/compressed_text_file.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_strict.hpp>
#include <gtopt/json/json_user_constraint.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/pampl_parser.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/run_manifest.hpp>

namespace gtopt
{

std::expected<void, std::string> load_user_constraints(Planning& planning)
{
  std::vector<std::string> uc_paths;
  if (const auto& uc_file = planning.system.user_constraint_file) {
    uc_paths.push_back(*uc_file);
  }
  for (const auto& f : planning.system.user_constraint_files) {
    uc_paths.push_back(f);
  }

  for (const auto& uc_name : uc_paths) {
    auto filepath = std::filesystem::path {uc_name};
    // Resolve relative paths against input_directory
    // A JSON file named `uc.json` may be stored as `uc.json.gz` /
    // `uc.json.zst` (plain wins; `resolve_json_file` leaves other names,
    // e.g. `.pampl`, unchanged).
    if (filepath.is_relative() && planning.options.input_directory) {
      auto alt = resolve_json_file(
          std::filesystem::path {*planning.options.input_directory} / filepath);
      if (std::filesystem::exists(alt)) {
        filepath = std::move(alt);
      }
    }
    filepath = resolve_json_file(filepath);
    const auto ext = filepath.extension().string();
    if (auto ok = sandbox_check(filepath, SandboxAccess::read); !ok) {
      return std::unexpected(ok.error());
    }

    try {
      // Determine next UID to avoid collisions with inline constraints
      const auto& existing = planning.system.user_constraint_array;
      Uid next_uid = Uid {1};
      for (const auto& uc : existing) {
        if (uc.uid >= next_uid) {
          // `uid + 1` on the largest uid would overflow (UB).
          if (uc.uid == std::numeric_limits<Uid>::max()) {
            return std::unexpected(std::format(
                "user constraint uid {} is the largest uid: no uid is left "
                "for the constraints of '{}'",
                uc.uid,
                filepath.string()));
          }
          next_uid = uc.uid + Uid {1};
        }
      }

      if (ext == ".pampl") {
        const auto& limits = planning.options.sanity_options.pampl_limits;
        auto pampl_result =
            PamplParser::parse_file(filepath.string(), next_uid, limits);

        // A param redefined by a second file (or by the JSON
        // user_param_array) with a DIFFERENT value is rejected: the two
        // definitions would fight over one name.  An identical
        // re-declaration is accepted with a warning and skipped — legacy
        // converter output declares shared penalty tiers (e.g.
        // ``soft_floor_penalty``) once per uc_<family>.pampl file (#1000).
        std::vector<UserParam> params_to_add;
        if (limits.effective_enable()) {
          const auto& existing_params = planning.system.user_param_array;
          for (auto& p : pampl_result.params) {
            const auto it =
                std::ranges::find(existing_params, p.name, &UserParam::name);
            if (it != existing_params.end()) {
              if (*it == p) {
                SPDLOG_WARN(
                    "PAMPL file '{}': ignoring re-declaration of param '{}' "
                    "(identical value; already defined by an earlier user "
                    "constraint file or user_param_array)",
                    filepath.string(),
                    p.name);
                continue;
              }
              return std::unexpected(std::format(
                  "PAMPL file '{}': param '{}' is already defined (by an "
                  "earlier user constraint file or user_param_array)",
                  filepath.string(),
                  p.name));
            }
            params_to_add.push_back(std::move(p));
          }
        } else {
          params_to_add = std::move(pampl_result.params);
        }
        SPDLOG_INFO(
            "Loaded {} constraint(s) and {} param(s) from PAMPL"
            " file '{}'",
            pampl_result.constraints.size(),
            params_to_add.size(),
            filepath.string());

        auto& arr = planning.system.user_constraint_array;
        arr.insert(arr.end(),
                   std::make_move_iterator(pampl_result.constraints.begin()),
                   std::make_move_iterator(pampl_result.constraints.end()));

        auto& parr = planning.system.user_param_array;
        parr.insert(parr.end(),
                    std::make_move_iterator(params_to_add.begin()),
                    std::make_move_iterator(params_to_add.end()));
      } else {
        // Default: treat as JSON array of UserConstraint
        auto file_content = read_json_input_text(filepath);
        if (!file_content) {
          return std::unexpected(std::format(
              "Cannot read user_constraint_file '{}'", filepath.string()));
        }
        record_input_file(manifest_role::pampl, filepath, "json");
        check_json_strict(
            *file_content, JsonStrictRoot::user_constraints, filepath.string());
        auto loaded = daw::json::from_json<std::vector<UserConstraint>>(
            json_document(*file_content), BoundedParsePolicy);
        SPDLOG_INFO("Loaded {} user constraint(s) from JSON file '{}'",
                    loaded.size(),
                    filepath.string());

        auto& arr = planning.system.user_constraint_array;
        arr.insert(arr.end(),
                   std::make_move_iterator(loaded.begin()),
                   std::make_move_iterator(loaded.end()));
      }

    } catch (const std::exception& ex) {
      return std::unexpected(
          std::format("Error loading user_constraint_file '{}': {}",
                      filepath.string(),
                      ex.what()));
    }
  }
  return {};
}

}  // namespace gtopt
