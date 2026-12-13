/**
 * @file      validation_framework.cpp
 * @brief     ValidationResult, ValidationExecutor and the reporters
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cstddef>
#include <format>
#include <future>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <gtopt/hardware_info.hpp>
#include <gtopt/json/json_validation.hpp>
#include <gtopt/json/json_write.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/solver_monitor.hpp>
#include <gtopt/validation/check_runner.hpp>
#include <gtopt/validation/diagnostic.hpp>
#include <gtopt/validation/report.hpp>
#include <gtopt/work_pool.hpp>

namespace gtopt
{

// ─── ValidationResult ───────────────────────────────────────────────────────

void ValidationResult::add(Diagnostic diag)
{
  if (diag.severity == Severity::error) {
    add_error(std::move(diag.message), std::move(diag.meta));
  } else {
    add_warning(std::move(diag.message), std::move(diag.meta));
  }
}

namespace
{

/// Push @p msg and align @p metas with @p lines before adding @p meta.
void push_line(std::vector<std::string>& lines,
               std::vector<DiagnosticMeta>& metas,
               std::string msg,
               DiagnosticMeta meta)
{
  if (meta != DiagnosticMeta {}) {
    metas.resize(lines.size());
    metas.push_back(std::move(meta));
  }
  lines.push_back(std::move(msg));
}

}  // namespace

void ValidationResult::add_error(std::string message, DiagnosticMeta meta)
{
  push_line(errors, error_meta, std::move(message), std::move(meta));
}

void ValidationResult::add_warning(std::string message, DiagnosticMeta meta)
{
  push_line(warnings, warning_meta, std::move(message), std::move(meta));
}

DiagnosticMeta ValidationResult::meta_of(Severity s, std::size_t i) const
{
  const auto& metas = s == Severity::error ? error_meta : warning_meta;
  return i < metas.size() ? metas[i] : DiagnosticMeta {};
}

std::vector<Diagnostic> ValidationResult::diagnostics() const
{
  std::vector<Diagnostic> out;
  out.reserve(size());
  for (std::size_t i = 0; i < warnings.size(); ++i) {
    out.push_back(Diagnostic {
        .severity = Severity::warning,
        .meta = meta_of(Severity::warning, i),
        .message = warnings[i],
    });
  }
  for (std::size_t i = 0; i < errors.size(); ++i) {
    out.push_back(Diagnostic {
        .severity = Severity::error,
        .meta = meta_of(Severity::error, i),
        .message = errors[i],
    });
  }
  return out;
}

namespace
{

/// Move @p src_lines / @p src_meta to the end of @p lines / @p metas;
/// a line without a family gets @p family.
void append_lines(std::vector<std::string>& lines,
                  std::vector<DiagnosticMeta>& metas,
                  std::vector<std::string>& src_lines,
                  std::vector<DiagnosticMeta>& src_meta,
                  std::string_view family)
{
  if (src_lines.empty()) {
    return;
  }
  const bool stamp = !family.empty();
  if (stamp || !src_meta.empty()) {
    metas.resize(lines.size());
    for (std::size_t i = 0; i < src_lines.size(); ++i) {
      auto meta =
          i < src_meta.size() ? std::move(src_meta[i]) : DiagnosticMeta {};
      if (stamp && meta.family.empty()) {
        meta.family = std::string {family};
      }
      metas.push_back(std::move(meta));
    }
  }
  lines.insert(lines.end(),
               std::make_move_iterator(src_lines.begin()),
               std::make_move_iterator(src_lines.end()));
}

}  // namespace

void ValidationResult::append(ValidationResult&& other, std::string_view family)
{
  auto src = std::move(other);
  append_lines(errors, error_meta, src.errors, src.error_meta, family);
  append_lines(warnings, warning_meta, src.warnings, src.warning_meta, family);
}

// ─── ValidationExecutor ─────────────────────────────────────────────────────

int resolve_validation_threads(int threads) noexcept
{
  if (threads == 1) {
    return 1;
  }
  const auto cores = static_cast<int>(std::max(physical_concurrency(), 1U));
  if (threads <= 0) {
    return cores;
  }
  return threads;
}

ValidationExecutor::ValidationExecutor(int threads,
                                       bool parallel_allowed,
                                       std::string_view label)
    : m_threads_(parallel_allowed ? resolve_validation_threads(threads) : 1)
    , m_label_(label)
{
}

ValidationExecutor::~ValidationExecutor() = default;

void ValidationExecutor::for_each_index(
    std::size_t n,
    const std::function<void(std::size_t)>& fn,
    const std::vector<std::size_t>& order)
{
  if (n == 0) {
    return;
  }
  if (!parallel() || n == 1) {
    for (std::size_t i = 0; i < n; ++i) {
      fn(i);
    }
    return;
  }
  if (!m_pool_) {
    const auto cores =
        static_cast<double>(std::max(physical_concurrency(), 1U));
    m_pool_ = make_solver_work_pool(
        /*cpu_factor=*/static_cast<double>(m_threads_) / cores,
        /*cpu_threshold_override=*/0.0,
        /*scheduler_interval=*/std::chrono::milliseconds(50),
        /*memory_limit_mb=*/0.0,
        /*pool_label=*/m_label_);
  }
  std::vector<std::size_t> seq;
  if (order.size() == n) {
    seq = order;
  } else {
    seq.resize(n);
    std::ranges::iota(seq, std::size_t {0});
  }
  std::vector<std::future<void>> futures;
  futures.reserve(n);
  for (const auto i : seq) {
    futures.push_back(submit_or_run_inline(*m_pool_, [&fn, i] { fn(i); }));
  }
  // joins every task before the first failure propagates
  get_all_futures(futures);
}

std::string CheckRunReport::slowest(std::size_t n) const
{
  std::vector<const CheckTiming*> byms;
  byms.reserve(timings.size());
  for (const auto& t : timings) {
    if (!t.skipped) {
      byms.push_back(&t);
    }
  }
  std::ranges::stable_sort(
      byms, [](const auto* a, const auto* b) { return a->ms > b->ms; });
  std::string out;
  for (std::size_t i = 0; i < std::min(n, byms.size()); ++i) {
    out += std::format("{}{} ({:.1f} ms)",
                       out.empty() ? "" : ", ",
                       byms[i]->family,
                       byms[i]->ms);
  }
  return out;
}

// ─── Reporters ──────────────────────────────────────────────────────────────

void log_validation_result(const ValidationResult& result,
                           std::string_view prefix)
{
  for (const auto& warn : result.warnings) {
    SPDLOG_WARN("{}: {}", prefix, warn);
  }
  for (const auto& err : result.errors) {
    SPDLOG_ERROR("{}: {}", prefix, err);
  }
}

ValidationReport make_validation_report(const ValidationResult& result)
{
  ValidationReport rep {
      .ok = result.ok(),
      .num_errors = result.errors.size(),
      .num_warnings = result.warnings.size(),
  };
  for (auto& d : result.diagnostics()) {
    rep.diagnostics.push_back(ValidationReportRow {
        .severity = std::string {severity_name(d.severity)},
        .family = std::move(d.meta.family),
        .rule = std::move(d.meta.rule),
        .element_class = std::move(d.meta.element_class),
        .uid = std::move(d.meta.uid),
        .name = std::move(d.meta.name),
        .field = std::move(d.meta.field),
        .value = std::move(d.meta.value),
        .message = std::move(d.message),
    });
  }
  return rep;
}

std::string validation_result_to_json(const ValidationResult& result)
{
  return to_json_text(make_validation_report(result), "validation report");
}

}  // namespace gtopt
