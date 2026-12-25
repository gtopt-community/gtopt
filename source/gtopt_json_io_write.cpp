/**
 * @file      gtopt_json_io_write.cpp
 * @brief     JSON serialization of Planning (split from gtopt_json_io.cpp)
 * @date      2026-04-09
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Contains write_json_output() — instantiates to_json(Planning).
 * Splitting into its own TU lets it compile in parallel with parsing.
 */

#include <expected>
#include <filesystem>
#include <format>
#include <string>

#include <gtopt/atomic_file.hpp>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/json/json_write.hpp>
#include <gtopt/json_canonicalize.hpp>
#include <gtopt/logging.hpp>
#include <spdlog/stopwatch.h>

namespace gtopt
{

namespace
{

/// Confidential mode: write the public part of @p planning (no reserve
/// market, no δ) as usual (sealed with `encrypt_outputs`) and the removed
/// part as `<stem>.confidential.json.gtseal`, or omit it.
[[nodiscard]] std::expected<void, std::string> write_confidential_json(
    const Planning& planning,
    const std::filesystem::path& jpath,
    const Provenance* provenance)
{
  Planning pub = planning;
  const auto split = split_confidential(pub);
  pub.options.reserve_market_options.delta_array.clear();
  // the table names every element, also the ones removed above
  pub.element_origins.reset();
  std::string json_text;
  try {
    json_text = to_json_text(pub, "planning JSON");
    if (provenance != nullptr && !pub.provenance.has_value()
        && json_text.size() >= 2 && json_text.front() == '{')
    {
      const auto member =
          std::format("\"provenance\":{}",
                      to_json_text(*provenance, "planning JSON provenance"));
      const bool empty_object =
          json_text.find_first_not_of(" \t\r\n", 1) == json_text.rfind('}');
      json_text.insert(1, empty_object ? member : member + ",");
    }
  } catch (const daw::json::json_exception& ex) {
    return std::unexpected(
        std::format("JSON serialization error for file '{}': {}",
                    jpath.string(),
                    ex.what()));
  }
  json_text += '\n';
  if (auto w = write_output_text(jpath, json_text); !w) {
    return std::unexpected(std::move(w.error()));
  }
  if (!split.any) {
    return {};
  }
  const auto& mode = ConfidentialMode::instance();
  if (!mode.audit_sealed()) {
    SPDLOG_INFO("  {}: confidential reserve-market data omitted",
                jpath.string());
    return {};
  }
  auto conf = jpath;
  conf.replace_extension(".confidential.json");
  const auto w = mode.write_sealed(conf, split.confidential_json);
  if (!w) {
    return std::unexpected(
        std::format("cannot seal {}: {}", conf.string(), w.error()));
  }
  SPDLOG_INFO("  confidential reserve-market data sealed to {}", w->string());
  return {};
}

}  // namespace

std::string planning_to_json_string(const Planning& planning)
{
  return to_json_text(planning, "planning JSON");
}

std::expected<void, std::string> write_json_output(const Planning& planning,
                                                   const std::string& json_file,
                                                   const Provenance* provenance)
{
  const spdlog::stopwatch sw;
  if (confidential_mode_active()) {
    std::filesystem::path cpath(json_file);
    cpath.replace_extension(".json");
    return write_confidential_json(planning, cpath, provenance);
  }
  std::filesystem::path jpath(json_file);

  try {
    jpath.replace_extension(".json");
  } catch (const std::filesystem::filesystem_error& ex) {
    return std::unexpected(
        std::format("Filesystem error processing JSON output path '{}': {}",
                    json_file,
                    ex.what()));
  }

  try {
    auto json_text = to_json_text(planning, "planning JSON");
    if (provenance != nullptr && !planning.provenance.has_value()
        && json_text.size() >= 2 && json_text.front() == '{')
    {
      // Splice the member in as the first key of the top-level object.
      const auto member =
          std::format("\"provenance\":{}",
                      to_json_text(*provenance, "planning JSON provenance"));
      const bool empty_object =
          json_text.find_first_not_of(" \t\r\n", 1) == json_text.rfind('}');
      json_text.insert(1, empty_object ? member : member + ",");
    }
    // Output rename: when `model_options.naming_dialect` is set,
    // rewrite canonical object keys to the dialect's aliases.  Empty
    // dialect short-circuits to a verbatim copy inside
    // `decanonicalize_json_keys`, so the no-feature path stays cheap.
    const auto& dialect_opt = planning.options.model_options.naming_dialect;
    if (dialect_opt.has_value() && !dialect_opt->empty()) {
      json_text = decanonicalize_json_keys(json_text, *dialect_opt);
    }
    json_text += '\n';
    // Atomic replace: a full disk or a quota never leaves
    // a truncated JSON file under the final name.  The directory must
    // exist, as with the plain stream before.
    if (auto written = write_file_atomic(jpath,
                                         json_text,
                                         AtomicFileOptions {
                                             .create_parents = false,
                                         });
        !written)
    {
      return std::unexpected(
          std::format("Failed to create JSON output file '{}': {}",
                      jpath.string(),
                      written.error()));
    }
  } catch (const daw::json::json_exception& ex) {
    return std::unexpected(
        std::format("JSON serialization error for file '{}': {}",
                    jpath.string(),
                    ex.what()));
  }

  SPDLOG_INFO("  Write system json file time {:.3f}s", sw.elapsed().count());
  return {};
}

std::string planning_options_to_json(const PlanningOptions& options)
{
  if (confidential_mode_active()) {
    PlanningOptions redacted = options;
    redact_confidential_options(redacted);
    return to_json_text(redacted, "planning options");
  }
  return to_json_text(options, "planning options");
}

std::expected<std::string, std::string> options_json_text(
    const Planning& planning)
{
  try {
    // Confidential market mode: the operator delta / offer data of a
    // sealed planning file never goes to stdout in the clear (the same
    // redaction as every other options echo, `planning_options_to_json`).
    PlanningOptions options = planning.options;
    redact_confidential_options(options);
    return to_json_text(options, "--check-options");
  } catch (const daw::json::json_exception& ex) {
    return std::unexpected(std::format(
        "--check-options: JSON serialization error: {}", ex.what()));
  }
}

}  // namespace gtopt
