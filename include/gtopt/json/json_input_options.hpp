/**
 * @file      json_input_options.hpp
 * @brief     JSON contract of InputOptions (`options.input_options`)
 * @date      2026-12-05
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <string>

#include <daw/json/daw_json_link.h>
#include <gtopt/enum_option.hpp>
#include <gtopt/input_options.hpp>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_write.hpp>

namespace daw::json
{
using gtopt::InputOptions;

/// The enum fields are strings in JSON, parsed with `require_enum` so a
/// typo is a hard error; the cache switches are plain booleans.
struct InputOptionsConstructor
{
  [[nodiscard]] InputOptions operator()(OptName csv_delimiter,
                                        OptName csv_decimal,
                                        OptName null_cells,
                                        OptName missing_rows,
                                        OptName missing_cuts_file,
                                        OptName long_index_build,
                                        OptBool schedule_value_cache,
                                        OptBool uc_expression_cache) const
  {
    InputOptions opts;
    opts.schedule_value_cache = schedule_value_cache;
    opts.uc_expression_cache = uc_expression_cache;
    if (csv_delimiter) {
      opts.csv_delimiter = gtopt::require_enum<gtopt::CsvDelimiter>(
          "csv_delimiter", *csv_delimiter);
    }
    if (csv_decimal) {
      opts.csv_decimal =
          gtopt::require_enum<gtopt::CsvDecimal>("csv_decimal", *csv_decimal);
    }
    if (null_cells) {
      opts.null_cells =
          gtopt::require_enum<gtopt::NullCellPolicy>("null_cells", *null_cells);
    }
    if (missing_rows) {
      opts.missing_rows = gtopt::require_enum<gtopt::MissingRowsPolicy>(
          "missing_rows", *missing_rows);
    }
    if (missing_cuts_file) {
      opts.missing_cuts_file =
          gtopt::require_enum<gtopt::MissingCutsFilePolicy>("missing_cuts_file",
                                                            *missing_cuts_file);
    }
    if (long_index_build) {
      opts.long_index_build = gtopt::require_enum<gtopt::LongIndexBuild>(
          "long_index_build", *long_index_build);
    }
    return opts;
  }
};

template<>
struct json_data_contract<InputOptions>
{
  using constructor_t = InputOptionsConstructor;

  using type = json_member_list<json_string_null<"csv_delimiter", OptName>,
                                json_string_null<"csv_decimal", OptName>,
                                json_string_null<"null_cells", OptName>,
                                json_string_null<"missing_rows", OptName>,
                                json_string_null<"missing_cuts_file", OptName>,
                                json_string_null<"long_index_build", OptName>,
                                json_bool_null<"schedule_value_cache", OptBool>,
                                json_bool_null<"uc_expression_cache", OptBool>>;

  static auto to_json_data(InputOptions const& opt)
  {
    const auto name = [](const auto& value) -> OptName
    {
      return value ? OptName {std::string(gtopt::enum_name(*value))}
                   : OptName {};
    };
    return gtopt::json_tuple(name(opt.csv_delimiter),
                             name(opt.csv_decimal),
                             name(opt.null_cells),
                             name(opt.missing_rows),
                             name(opt.missing_cuts_file),
                             name(opt.long_index_build),
                             opt.schedule_value_cache,
                             opt.uc_expression_cache);
  }
};

}  // namespace daw::json
