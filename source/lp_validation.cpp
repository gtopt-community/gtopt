/**
 * @file      lp_validation.cpp
 * @brief     Implementation of build-time LP validation hooks
 * @date      2026-05-01
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/logging.hpp>
#include <gtopt/lp_validation.hpp>

namespace gtopt
{

namespace
{

inline void push_offender(LpValidationStats::OffenderList& list,
                          std::string_view location,
                          double value)
{
  if (list.size() < LpValidationStats::k_offenders_capped) {
    list.push_back(LpValidationStats::Offender {
        .location = std::string {location},
        .value = value,
    });
  }
}

/// Route one LP_VALIDATION finding: under `aggregate_warnings` (default)
/// count it in the process-wide `LpDiagTally` and log the line at DEBUG;
/// otherwise WARN as before.  Either way at most `max_warnings_per_kind`
/// lines per LP.  `prev_count` is this LP's count of the kind BEFORE the
/// finding (0 = first finding of the kind on this LP = one more cell).
void route_validation_finding(const LpValidationOptions& cfg,
                              std::string_view kind,
                              std::size_t prev_count,
                              std::string_view location,
                              const std::string& line,
                              bool informational = false)
{
  const auto cap = static_cast<size_t>(cfg.effective_max_warnings_per_kind());
  if (cfg.effective_aggregate_warnings()) {
    LpDiagTally::instance().record(
        kind, 1, prev_count == 0, location, informational);
    if (prev_count < cap) {
      SPDLOG_DEBUG("{}", line);
    }
    return;
  }
  if (prev_count < cap) {
    SPDLOG_WARN("{}", line);
  }
}

}  // namespace

LpDiagTally& LpDiagTally::instance() noexcept
{
  static LpDiagTally tally;
  return tally;
}

void LpDiagTally::record(std::string_view kind,
                         std::size_t count,
                         bool new_cell,
                         std::string_view example,
                         bool informational)
{
  if (count == 0) {
    return;
  }
  const std::scoped_lock lock {m_mutex_};
  auto it = std::ranges::find(m_entries_, kind, &Entry::kind);
  if (it == m_entries_.end()) {
    m_entries_.push_back(Entry {
        .kind = std::string {kind},
        .cells = 0,
        .total = 0,
        .first_example = std::string {example},
        .informational = informational,
    });
    it = std::prev(m_entries_.end());
  }
  it->total += count;
  if (new_cell) {
    ++it->cells;
  }
}

std::vector<LpDiagTally::Entry> LpDiagTally::snapshot() const
{
  const std::scoped_lock lock {m_mutex_};
  return m_entries_;
}

std::size_t LpDiagTally::flush(std::string_view stage)
{
  std::vector<Entry> entries;
  {
    const std::scoped_lock lock {m_mutex_};
    entries.swap(m_entries_);
  }
  for (const auto& e : entries) {
    GTOPT_LOG(e.informational ? spdlog::level::info : spdlog::level::warn,
              "{}: {} in {} cell(s) [{}] — first: {} (per-cell detail at debug "
              "level; lp_matrix_options.validation.aggregate_warnings=false "
              "logs every cell)",
              e.kind,
              e.total,
              e.cells,
              stage,
              e.first_example);
  }
  return entries.size();
}

void LpDiagTally::reset()
{
  const std::scoped_lock lock {m_mutex_};
  m_entries_.clear();
}

void LpValidationStats::note_coeff(double v,
                                   std::string_view location,
                                   const LpValidationOptions& cfg)
{
  if (!cfg.effective_enable()) {
    return;
  }
  if (!std::isfinite(v)) {  // NaN / ±inf: guard min/max from poisoning
    note_nan(v, "coeff", location, cfg);
    return;
  }
  const double abs_v = std::abs(v);
  if (abs_v == 0.0) {
    return;
  }

  // Track running min/max for the summary verdict.
  max_abs_coeff = std::max(abs_v, max_abs_coeff);
  min_abs_coeff = std::min(abs_v, min_abs_coeff);

  if (abs_v > cfg.effective_coeff_warn_max()) {
    route_validation_finding(
        cfg,
        "LP_VALIDATION huge coefficient",
        coeff_huge_count,
        std::format("|a|={:.3e} at {}", v, location),
        std::format(
            "LP_VALIDATION huge coefficient |a|={:.3e} at {}", v, location));
    push_offender(first_huge_coeffs, location, v);
    ++coeff_huge_count;
  } else if (abs_v < cfg.effective_coeff_warn_min()) {
    route_validation_finding(
        cfg,
        "LP_VALIDATION tiny coefficient",
        coeff_tiny_count,
        std::format("|a|={:.3e} at {}", v, location),
        std::format(
            "LP_VALIDATION tiny coefficient |a|={:.3e} at {}", v, location));
    push_offender(first_tiny_coeffs, location, v);
    ++coeff_tiny_count;
  }
}

void LpValidationStats::note_bound(double v,
                                   std::string_view location,
                                   const LpValidationOptions& cfg)
{
  if (!cfg.effective_enable()) {
    return;
  }
  if (std::isnan(v)) {  // never legitimate — count + ERROR
    note_nan(v, "bound", location, cfg);
    return;
  }
  if (!std::isfinite(v)) {  // ±inf: legitimate no-bound sentinel
    return;
  }
  const double abs_v = std::abs(v);
  if (abs_v <= cfg.effective_bound_warn_max()) {
    return;
  }

  route_validation_finding(
      cfg,
      "LP_VALIDATION huge bound",
      bound_huge_count,
      std::format("|b|={:.3e} at {}", v, location),
      std::format("LP_VALIDATION huge bound |b|={:.3e} at {}", v, location));
  push_offender(first_huge_bounds, location, v);
  ++bound_huge_count;
}

void LpValidationStats::note_rhs(double v,
                                 std::string_view location,
                                 const LpValidationOptions& cfg)
{
  if (!cfg.effective_enable()) {
    return;
  }
  if (std::isnan(v)) {  // never legitimate — count + ERROR
    note_nan(v, "rhs", location, cfg);
    return;
  }
  if (!std::isfinite(v)) {  // ±inf: legitimate no-bound sentinel
    return;
  }
  const double abs_v = std::abs(v);
  if (abs_v <= cfg.effective_rhs_warn_max()) {
    return;
  }

  route_validation_finding(
      cfg,
      "LP_VALIDATION huge RHS",
      rhs_huge_count,
      std::format("|r|={:.3e} at {}", v, location),
      std::format("LP_VALIDATION huge RHS |r|={:.3e} at {}", v, location));
  push_offender(first_huge_rhs, location, v);
  ++rhs_huge_count;
}

void LpValidationStats::note_obj(double v,
                                 std::string_view location,
                                 const LpValidationOptions& cfg)
{
  if (!cfg.effective_enable()) {
    return;
  }
  if (!std::isfinite(v)) {  // NaN / ±inf cost: never legitimate
    note_nan(v, "obj", location, cfg);
    return;
  }
  const double abs_v = std::abs(v);
  if (abs_v <= cfg.effective_obj_warn_max()) {
    return;
  }

  route_validation_finding(
      cfg,
      "LP_VALIDATION huge objective",
      obj_huge_count,
      std::format("|c|={:.3e} at {}", v, location),
      std::format(
          "LP_VALIDATION huge objective |c|={:.3e} at {}", v, location));
  push_offender(first_huge_obj, location, v);
  ++obj_huge_count;
}

void LpValidationStats::note_nan(double v,
                                 std::string_view kind,
                                 std::string_view location,
                                 const LpValidationOptions& cfg)
{
  // NaN is a hard modelling/numerics fault — unlike ±infinity (a
  // legitimate "no bound" sentinel the solvers handle correctly), a NaN
  // fed to the solver can make it iterate forever (NaN never satisfies
  // its termination tests; observed 2026-07-02 as a multi-hour CPLEX
  // wedge on a NaN Benders cut).  Logged at ERROR, not WARN.
  const auto cap = static_cast<size_t>(cfg.effective_max_warnings_per_kind());
  if (nan_count < cap) {
    std::string_view what = "NaN";
    if (std::isinf(v)) {
      what = v > 0 ? "+Inf" : "-Inf";
    } else if (!std::isnan(v)) {
      // finite but at / past the solver infinity (an unbounded sentinel
      // used as a coefficient)
      what = v > 0 ? "+Inf-sized" : "-Inf-sized";
    }
    SPDLOG_ERROR("LP_VALIDATION {} {} at {}", what, kind, location);
  }
  push_offender(first_nans, location, v);
  ++nan_count;
}

void LpValidationStats::note_filtered(double original,
                                      double eps,
                                      std::string_view location,
                                      const LpValidationOptions& cfg)
{
  if (!cfg.effective_enable()) {
    return;
  }
  // Only flag when the dropped value is non-trivial.  Anything below
  // 1e-15 is rounding dust the user already implicitly accepts.
  if (std::abs(original) < 1e-15) {
    return;
  }

  route_validation_finding(
      cfg,
      "LP_VALIDATION coefficient filtered to 0",
      coeff_filtered_count,
      std::format("{:.3e} (eps={:.3e}) at {}", original, eps, location),
      std::format(
          "LP_VALIDATION coefficient {:.3e} filtered to 0 (eps={:.3e}) at {}",
          original,
          eps,
          location),
      /*informational=*/true);
  push_offender(first_filtered_coeffs, location, original);
  ++coeff_filtered_count;
}

std::string LpValidationStats::non_finite_message(
    std::string_view lp_name) const
{
  std::string msg = std::format(
      "LP '{}' holds {} non-finite entr{} (NaN, or +-Inf in a coefficient /"
      " objective cost, or a coefficient at / past the solver infinity)",
      lp_name,
      nan_count,
      nan_count == 1 ? "y" : "ies");
  if (!first_nans.empty()) {
    msg += "; first:";
    for (const auto& o : first_nans) {
      msg += std::format(" [{} = {}]", o.location, o.value);
    }
  }
  msg +=
      ". Refusing to solve; set lp_matrix_options.validation."
      "non_finite_fatal=false to log and continue";
  return msg;
}

void LpValidationStats::throw_if_blocks_solve(const LpValidationOptions& cfg,
                                              std::string_view lp_name) const
{
  if (blocks_solve(cfg)) {
    throw LpNonFiniteError(non_finite_message(lp_name));
  }
}

void LpValidationStats::log_summary(spdlog::logger& lg) const
{
  if (clean()) {
    return;
  }
  lg.info(
      "LP_VALIDATION summary: coeff_huge={} coeff_tiny={} filtered={} "
      "bound_huge={} rhs_huge={} obj_huge={} nan={} |coeff|=[{:.3e},{:.3e}]",
      coeff_huge_count,
      coeff_tiny_count,
      coeff_filtered_count,
      bound_huge_count,
      rhs_huge_count,
      obj_huge_count,
      nan_count,
      (min_abs_coeff == std::numeric_limits<double>::infinity())
          ? 0.0
          : min_abs_coeff,
      max_abs_coeff);
}

void LpValidationStats::log_summary() const
{
  if (const auto logger = spdlog::default_logger(); logger) {
    log_summary(*logger);
  }
}

}  // namespace gtopt
