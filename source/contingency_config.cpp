/**
 * @file      contingency_config.cpp
 * @brief     Parsing of the `contingency_*` model options
 * @date      Thu Dec  3 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cmath>
#include <format>

#include <gtopt/builtin_defaults.hpp>
#include <gtopt/contingency_check.hpp>
#include <gtopt/model_options.hpp>

namespace gtopt
{

std::string_view rating_name(ContingencyRating r) noexcept
{
  switch (r) {
    case ContingencyRating::normal:
      return "normal";
    case ContingencyRating::lte:
      return "lte";
    case ContingencyRating::ste:
      return "ste";
  }
  return "ste";
}

bool parse_rating(std::string_view name, ContingencyRating& out) noexcept
{
  if (name == "normal") {
    out = ContingencyRating::normal;
  } else if (name == "lte") {
    out = ContingencyRating::lte;
  } else if (name == "ste") {
    out = ContingencyRating::ste;
  } else {
    return false;
  }
  return true;
}

std::expected<ContingencyConfig, std::string> ContingencyConfig::from(
    const ModelOptions& mo)
{
  ContingencyConfig c;
  const auto bad =
      [](std::string_view opt, std::string_view got, std::string_view expected)
  {
    return std::unexpected(
        std::format("{} must be {} (got '{}')", opt, expected, got));
  };

  const auto mode = mo.contingency_mode.value_or(
      DefaultRef<std::string> {"model", "contingency-mode"});
  if (mode == "off") {
    c.mode = ContingencyMode::off;
  } else if (mode == "report") {
    c.mode = ContingencyMode::report;
  } else if (mode == "preventive") {
    c.mode = ContingencyMode::preventive;
  } else if (mode == "corrective") {
    c.mode = ContingencyMode::corrective;
  } else {
    return bad(
        "contingency_mode", mode, "off, report, preventive or corrective");
  }

  const auto aut = mo.contingency_auto.value_or(
      DefaultRef<std::string> {"model", "contingency-auto"});
  if (aut == "none") {
    c.auto_list = ContingencyAuto::none;
  } else if (aut == "lines") {
    c.auto_list = ContingencyAuto::lines;
  } else if (aut == "generators") {
    c.auto_list = ContingencyAuto::generators;
  } else if (aut == "all") {
    c.auto_list = ContingencyAuto::all;
  } else {
    return bad("contingency_auto", aut, "none, lines, generators or all");
  }
  c.min_kv = mo.contingency_min_kv.value_or(
      DefaultRef<Real> {"model", "contingency-min-kv"});
  if (!std::isfinite(c.min_kv) || c.min_kv < 0.0) {
    return std::unexpected(
        std::string {"contingency_min_kv must be finite and >= 0"});
  }

  if (const auto ph = mo.contingency_phases.value_or(
          DefaultRef<std::string> {"model", "contingency-phases"});
      ph != "operational" && ph != "all")
  {
    return bad("contingency_phases", ph, "operational or all");
  }

  const auto scr = mo.contingency_screening.value_or(
      DefaultRef<std::string> {"model", "contingency-screening"});
  if (scr == "lazy") {
    c.screening = ContingencyScreening::lazy;
  } else if (scr == "full") {
    c.screening = ContingencyScreening::full;
  } else {
    return bad("contingency_screening", scr, "lazy or full");
  }

  if (const auto r = mo.contingency_rating.value_or(
          DefaultRef<std::string> {"model", "contingency-rating"});
      !parse_rating(r, c.rating))
  {
    return bad("contingency_rating", r, "normal, lte or ste");
  }
  c.post_rating = c.rating;

  c.corrective_minutes = mo.contingency_corrective_minutes.value_or(
      DefaultRef<Real> {"model", "contingency-corrective-minutes"});
  if (!std::isfinite(c.corrective_minutes) || c.corrective_minutes < 0.0) {
    return std::unexpected(
        std::string {"contingency_corrective_minutes must be finite and >= 0"});
  }
  if (mo.contingency_post_rating.has_value()) {
    const auto pr = mo.contingency_post_rating.value_or("");
    if (!parse_rating(pr, c.post_rating)) {
      return bad("contingency_post_rating", pr, "normal, lte or ste");
    }
  } else if (c.corrective_minutes > 0.0) {
    c.post_rating = ContingencyRating::lte;
  }

  const auto copy = mo.contingency_copy.value_or(
      DefaultRef<std::string> {"model", "contingency-copy"});
  if (copy != "angles") {
    return bad("contingency_copy", copy, "angles");
  }

  c.penalty = mo.contingency_penalty.value_or(
      DefaultRef<Real> {"model", "contingency-penalty"});
  if (!std::isfinite(c.penalty) || c.penalty < 0.0) {
    return std::unexpected(
        std::string {"contingency_penalty must be finite and >= 0"});
  }
  c.tolerance = mo.contingency_tolerance.value_or(
      DefaultRef<double> {"model", "contingency-tolerance"});
  if (!std::isfinite(c.tolerance) || c.tolerance < 0.0) {
    return std::unexpected(
        std::string {"contingency_tolerance must be finite and >= 0"});
  }
  c.max_rows_per_round = mo.contingency_max_rows_per_round.value_or(
      DefaultRef<int> {"model", "contingency-max-rows-per-round"});
  if (c.max_rows_per_round < 1) {
    return std::unexpected(
        std::string {"contingency_max_rows_per_round must be >= 1"});
  }
  c.max_rounds = mo.contingency_max_rounds.value_or(
      DefaultRef<int> {"model", "contingency-max-rounds"});
  if (c.max_rounds < 0) {
    return std::unexpected(std::string {"contingency_max_rounds must be >= 0"});
  }
  c.lodf_threshold = mo.contingency_lodf_threshold.value_or(
      DefaultRef<double> {"model", "contingency-lodf-threshold"});
  if (!std::isfinite(c.lodf_threshold) || c.lodf_threshold < 0.0) {
    return std::unexpected(
        std::string {"contingency_lodf_threshold must be finite and >= 0"});
  }

  const auto isl = mo.contingency_islanding.value_or(
      DefaultRef<std::string> {"model", "contingency-islanding"});
  if (isl == "skip") {
    c.islanding = ContingencyIslanding::skip;
  } else if (isl == "error") {
    c.islanding = ContingencyIslanding::error;
  } else if (isl == "shed") {
    if (c.mode != ContingencyMode::corrective) {
      return std::unexpected(std::string {
          "contingency_islanding = 'shed' is supported in 'corrective' "
          "mode only (LODF screening is singular on islanding outages); "
          "use 'skip' (default) or 'error'"});
    }
    c.islanding = ContingencyIslanding::shed;
  } else {
    return bad("contingency_islanding", isl, "skip, error or shed");
  }
  return c;
}

}  // namespace gtopt
