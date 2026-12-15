/**
 * @file      json_write.cpp
 * @brief     Warning of the UTF-8 guard of `to_json_text`
 * @date      2026-12-07
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <string_view>

#include <gtopt/json/json_write.hpp>
#include <gtopt/logging.hpp>

namespace gtopt::json_write_detail
{

void warn_utf8_repaired(std::string_view what, std::string_view path)
{
  SPDLOG_WARN("{}: invalid UTF-8 in '{}' replaced by U+FFFD", what, path);
}

}  // namespace gtopt::json_write_detail
