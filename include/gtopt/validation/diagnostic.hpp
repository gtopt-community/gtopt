/**
 * @file      diagnostic.hpp
 * @brief     Structured validation diagnostics and ValidationResult
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Core of the validation framework (no Planning dependency, reusable by
 * any project that validates an input model, e.g. gtopt-stability):
 *
 *  - `Severity` and `Diagnostic`: one finding with its check family, an
 *    optional rule id, the element it concerns (class, uid, name, field,
 *    value) and the human message.
 *  - `ValidationResult`: the findings of a validation run.  The message
 *    text lives in the `errors` / `warnings` string vectors (the
 *    historical API: checks `push_back` into them, callers and tests read
 *    them), and the structured part in `error_meta` / `warning_meta`,
 *    aligned by index.  A line pushed through the string API carries no
 *    metadata of its own; the check runner (`check_runner.hpp`) stamps
 *    the family that produced it when it merges the per-check results.
 *    `diagnostics()` presents both as one `Diagnostic` list.
 *
 * See docs/validation-framework.md.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace gtopt
{

/// Severity of a validation finding.
enum class Severity : std::uint8_t
{
  warning,  ///< legal but suspicious; the run continues
  error,  ///< invalid input; the caller aborts
};

/// Name of a severity (`"warning"` / `"error"`).
[[nodiscard]] constexpr std::string_view severity_name(Severity s) noexcept
{
  return s == Severity::error ? "error" : "warning";
}

/// Structured part of a finding; every field is optional (empty).
struct DiagnosticMeta
{
  std::string family {};  ///< check family (registry name)
  std::string rule {};  ///< finer rule id within the family
  std::string element_class {};  ///< `Generator`, `Line`, ...
  std::string uid {};  ///< element uid, as text
  std::string name {};  ///< element name
  std::string field {};  ///< offending field (`pmax`, ...)
  std::string value {};  ///< offending value, as text

  [[nodiscard]] bool operator==(const DiagnosticMeta&) const = default;
};

/// One validation finding: severity, structure and the human message.
struct Diagnostic
{
  Severity severity {Severity::error};
  DiagnosticMeta meta {};
  std::string message {};

  [[nodiscard]] bool operator==(const Diagnostic&) const = default;
};

/**
 * @brief Result of a validation run
 *
 * `errors` (fatal) and `warnings` (non-fatal) hold the message text in
 * the order the checks produced it; when `errors` is non-empty the
 * caller should abort.  `error_meta` / `warning_meta` hold the
 * structured part of the line with the same index; they may be shorter
 * than the string vectors (missing entries mean "no metadata").
 */
struct ValidationResult
{
  std::vector<std::string> errors {};
  std::vector<std::string> warnings {};
  std::vector<DiagnosticMeta> error_meta {};
  std::vector<DiagnosticMeta> warning_meta {};

  [[nodiscard]] constexpr bool ok() const noexcept { return errors.empty(); }

  [[nodiscard]] bool operator==(const ValidationResult&) const = default;

  /// Add one structured finding (message + metadata).
  void add(Diagnostic diag);

  /// Add an error / a warning with optional metadata.
  void add_error(std::string message, DiagnosticMeta meta = {});
  void add_warning(std::string message, DiagnosticMeta meta = {});

  /// The metadata of line @p i (empty when it has none).
  [[nodiscard]] DiagnosticMeta meta_of(Severity s, std::size_t i) const;

  /// Every finding as a `Diagnostic`: warnings first, then errors, each
  /// in production order (the order they are logged in).
  [[nodiscard]] std::vector<Diagnostic> diagnostics() const;

  /// Append @p other (moved), keeping its order; lines without a family
  /// get @p family.  The merge step of the parallel runner.
  void append(ValidationResult&& other, std::string_view family = {});

  /// Number of findings of both severities.
  [[nodiscard]] std::size_t size() const noexcept
  {
    return errors.size() + warnings.size();
  }
};

}  // namespace gtopt
