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
#include <cstddef>
#include <expected>
#include <filesystem>
#include <format>
#include <iterator>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/compressed_text_file.hpp>
#include <gtopt/element_let.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_strict.hpp>
#include <gtopt/json/json_user_constraint.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/pampl_parser.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/system_arrays.hpp>

namespace gtopt
{

std::expected<std::size_t, std::string> load_user_constraints(
    Planning& planning)
{
  std::vector<std::string> uc_paths;
  if (const auto& uc_file = planning.system.user_constraint_file) {
    uc_paths.push_back(*uc_file);
  }
  for (const auto& f : planning.system.user_constraint_files) {
    uc_paths.push_back(f);
  }

  // `let` statements of every file, applied after the last one so that
  // two files that contradict each other are found.
  std::vector<ElementLet> lets;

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

    // Every element this file defines remembers it (cascade level
    // exclude_files / only_files); an identical re-declaration adds the
    // file to the element already there.
    const auto file_base = filepath.filename().string();
    auto& origins = planning.system.element_origins;
    const auto tag = [&](std::string_view array, const auto& element)
    {
      const auto [uid, name] = element_identity(element);
      origins.add(array, uid, name, file_base);
    };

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
        // The global run-time options (options.ampl + --set ampl.*)
        // replace the defaults of the file module's option params before
        // any value is folded (ampl_options.hpp).
        const auto& ampl = planning.options.ampl;
        auto pampl_result = PamplParser::parse_file(
            filepath.string(),
            next_uid,
            limits,
            ampl ? &*ampl : nullptr,
            planning.options.resource_limits.input_file_cap());

        // A param redefined by a second file (or by the JSON
        // user_param_array) with a DIFFERENT value is rejected: the two
        // definitions would fight over one name.  An identical
        // re-declaration is accepted with a warning and skipped — legacy
        // converter output declares shared penalty tiers (e.g.
        // ``soft_floor_penalty``) once per uc_<family>.pampl file (#1000).
        std::vector<UserParam> params_to_add;
        if (limits.effective_enable()) {
          auto& existing_params = planning.system.user_param_array;
          for (auto& p : pampl_result.params) {
            const auto it =
                std::ranges::find(existing_params, p.name, &UserParam::name);
            if (it != existing_params.end()) {
              if (*it == p) {
                tag("user_param_array", *it);
                // The param's folds in THIS file count too: a later value
                // (cascade level, reloaded case) cannot reach them.
                for (auto& use : p.folded.value_or(std::vector<Name> {})) {
                  auto& folded = it->folded.has_value() ? *it->folded
                                                        : it->folded.emplace();
                  if (!std::ranges::contains(folded, use)) {
                    folded.push_back(std::move(use));
                  }
                }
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

        for (const auto& uc : pampl_result.constraints) {
          tag("user_constraint_array", uc);
        }
        for (const auto& p : params_to_add) {
          tag("user_param_array", p);
        }
        auto& arr = planning.system.user_constraint_array;
        arr.insert(arr.end(),
                   std::make_move_iterator(pampl_result.constraints.begin()),
                   std::make_move_iterator(pampl_result.constraints.end()));

        auto& parr = planning.system.user_param_array;
        parr.insert(parr.end(),
                    std::make_move_iterator(params_to_add.begin()),
                    std::make_move_iterator(params_to_add.end()));

        // `var x binary;` columns.  Two files cannot declare the same
        // name: each would constrain a variable it does not own.
        auto& dvs = planning.system.decision_variable_array;
        for (auto& dv : pampl_result.decision_vars) {
          if (std::ranges::contains(dvs, dv.name, &DecisionVariable::name)) {
            return std::unexpected(std::format(
                "PAMPL file '{}': var '{}' is already defined (by an earlier "
                "user constraint file or decision_variable_array)",
                filepath.string(),
                dv.name));
          }
          Uid last_uid {0};
          for (const auto& other : dvs) {
            last_uid = std::max(last_uid, other.uid);
          }
          if (last_uid == std::numeric_limits<Uid>::max()) {
            return std::unexpected(
                std::format("PAMPL file '{}': no uid is left for var '{}'",
                            filepath.string(),
                            dv.name));
          }
          dv.uid = last_uid + Uid {1};
          tag("decision_variable_array", dv);
          dvs.push_back(std::move(dv));
        }
        lets.insert(lets.end(),
                    std::make_move_iterator(pampl_result.lets.begin()),
                    std::make_move_iterator(pampl_result.lets.end()));

        // Numeric sets and multi-dimensional params (OperatingMap
        // data): a name defined twice with other data is an
        // error, an identical re-definition is skipped.
        const auto merge_named =
            [&](auto& target,
                auto& source,
                std::string_view kind,
                std::string_view array) -> std::expected<void, std::string>
        {
          for (auto& item : source) {
            const auto it = std::ranges::find(
                target, item.name, [](const auto& x) { return x.name; });
            if (it != target.end()) {
              if (*it == item) {
                tag(array, *it);
                continue;
              }
              return std::unexpected(
                  std::format("PAMPL file '{}': {} '{}' is already defined",
                              filepath.string(),
                              kind,
                              item.name));
            }
            tag(array, item);
            target.push_back(std::move(item));
          }
          return {};
        };
        if (auto ok = merge_named(planning.system.user_set_array,
                                  pampl_result.user_sets,
                                  "set",
                                  "user_set_array");
            !ok)
        {
          return std::unexpected(ok.error());
        }
        if (auto ok = merge_named(planning.system.user_table_array,
                                  pampl_result.user_tables,
                                  "param",
                                  "user_table_array");
            !ok)
        {
          return std::unexpected(ok.error());
        }
      } else {
        // Default: treat as JSON array of UserConstraint
        auto file_content = read_json_input_text(
            filepath, planning.options.resource_limits.input_file_cap());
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

        for (const auto& uc : loaded) {
          tag("user_constraint_array", uc);
        }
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
  if (auto ok = apply_element_lets(planning.system, lets); !ok) {
    return std::unexpected(std::move(ok.error()));
  }
  return lets.size();
}

}  // namespace gtopt
