/**
 * @file      solver_status_document.cpp
 * @brief     Serialisation and atomic write of the status document
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The planning-free half of the status API: number rounding, the JSON
 * rendering (daw_json_link, `json_solver_status.hpp`) and the atomic
 * write of a `SolverStatusDocument`.  The SDDP / monolithic builders of
 * the document live in solver_status.cpp.
 */

#include <atomic>
#include <cmath>
#include <exception>
#include <expected>
#include <format>
#include <optional>
#include <string>

#include <gtopt/atomic_file.hpp>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/json/json_solver_status.hpp>
#include <gtopt/json/json_write.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/run_control.hpp>
#include <gtopt/solver_status_document.hpp>

namespace gtopt
{

std::optional<double> status_number(double value, int digits) noexcept
{
  if (!std::isfinite(value)) {
    return std::nullopt;
  }
  return status_rounded(value, digits);
}

double status_rounded(double value, int digits) noexcept
{
  if (!std::isfinite(value)) {
    return 0.0;
  }
  const double scale = std::pow(10.0, digits);
  const double rounded = std::round(value * scale) / scale;
  // Beyond 2^53 / scale the product loses the fraction anyway (or
  // overflows): keep the value as it is.
  return std::isfinite(rounded) ? rounded : value;
}

namespace
{

/// True while serialisation keeps failing (set by the first failure,
/// cleared by the next success): one warning per run of failures.
[[nodiscard]] std::atomic<bool>& status_serialisation_failing() noexcept
{
  static std::atomic<bool> failing {false};
  return failing;
}

void warn_status_serialisation_failure(const char* what) noexcept
{
  if (status_serialisation_failing().exchange(true, std::memory_order_relaxed))
  {
    return;  // already warned for this run of failures
  }
  try {
    SPDLOG_WARN(
        "solver_status.json: the status document cannot be serialised "
        "({}); status writes are skipped until it can (warned once)",
        what);
  } catch (...) {  // NOLINT(bugprone-empty-catch)
    // logging itself failed: monitoring only, keep solving
  }
}

}  // namespace

void redact_confidential_status(SolverStatusDocument& doc) noexcept
{
  doc.lower_bound.reset();
  doc.lower_bound_raw.reset();
  doc.upper_bound.reset();
  doc.agreement_rewards.reset();
  doc.upper_bound_net.reset();
  doc.gap.reset();
  doc.solve_bounds.reset();
  if (doc.history) {
    for (auto& e : *doc.history) {
      e.lower_bound.reset();
      e.lower_bound_raw.reset();
      e.upper_bound.reset();
      e.agreement_rewards.reset();
      e.upper_bound_net.reset();
      e.gap.reset();
      e.boundary.reset();
      e.scene_upper_bounds.clear();
      e.scene_lower_bounds.clear();
    }
  }
}

std::string solver_status_to_json(const SolverStatusDocument& doc) noexcept
{
  try {
    namespace opts = daw::json::options;
    std::optional<SolverStatusDocument> redacted;
    if (confidential_mode_active()) {
      redacted = doc;
      redact_confidential_status(*redacted);
    }
    auto json =
        to_json_text(redacted ? *redacted : doc,
                     "solver status",
                     opts::output_flags<opts::SerializationFormat::Pretty,
                                        opts::IndentationType::Space2>);
    json += '\n';
    status_serialisation_failing().store(false, std::memory_order_relaxed);
    return json;
  } catch (const std::exception& e) {
    // Monitoring output only: a failed serialisation skips the write
    // (e.g. a non-finite double assigned to a non-optional member: daw
    // refuses NaN / inf), but never silently.
    warn_status_serialisation_failure(e.what());
    return {};
  } catch (...) {
    warn_status_serialisation_failure("unknown exception");
    return {};
  }
}

std::expected<void, std::string> write_solver_status_document(
    const SolverStatusDocument& doc,
    const std::string& path,
    bool durable) noexcept
{
  try {
    if (path.empty()) {
      return std::unexpected(std::string {"empty status file path"});
    }
    const auto json = solver_status_to_json(doc);
    if (json.empty()) {
      return std::unexpected(
          std::format("{}: the status document cannot be serialised", path));
    }
    if (auto written =
            write_file_atomic(path,
                              json,
                              AtomicFileOptions {
                                  .mode = current_api_status_file_mode(),
                                  .sync_data = durable,
                              });
        !written)
    {
      return std::unexpected(std::move(written.error()));
    }
    return {};
  } catch (const std::exception& e) {
    return std::unexpected(std::string {e.what()});
  } catch (...) {
    return std::unexpected(std::string {"unknown exception"});
  }
}

}  // namespace gtopt
