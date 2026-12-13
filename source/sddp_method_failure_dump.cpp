/**
 * @file      sddp_method_failure_dump.cpp
 * @brief     SDDPMethod side of the aperture-failure and
 *            infeasibility-loop dumps (sddp_failure_dump.hpp)
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/benders_cut.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/sddp_failure_dump.hpp>
#include <gtopt/sddp_method.hpp>

namespace gtopt
{

namespace
{

/// `<Class>.<col>` of a state link (e.g. `Reservoir.efin`).
[[nodiscard]] std::string smfd_link_name(const StateVarLink& link)
{
  return std::format("{}.{}", link.class_name.full_name(), link.col_name);
}

/// The trial state of @p links (physical units).
[[nodiscard]] std::vector<LoopStateValue> smfd_trial_state_impl(
    std::span<const StateVarLink> links)
{
  std::vector<LoopStateValue> out;
  out.reserve(links.size());
  for (const auto& link : links) {
    out.push_back(LoopStateValue {
        .name = smfd_link_name(link),
        .uid = static_cast<int>(link.uid),
        // Physical, like `low` / `upp`: `trial_value` is in the
        // dependent column's LP units (physical / col_scale), which
        // mis-reported auto-scaled reservoirs at 1/scale of their state.
        .value = link_trial_value(link),
        .low = link.source_low,
        .upp = link.source_upp,
    });
  }
  return out;
}

/// The feasibility cuts stored for @p scene on phase @p src_phase_uid,
/// evaluated at the trial state of @p links: `Σ a·x ≥ rhs` in physical
/// units (the stored cut's units), violated when the activity falls
/// short of the rhs by more than 1e-6 relative.
[[nodiscard]] std::vector<LoopFeasibilityCut> smfd_feasibility_cuts(
    std::span<const StoredCut> cuts,
    PhaseUid src_phase_uid,
    std::span<const StateVarLink> links)
{
  std::vector<LoopFeasibilityCut> out;
  for (const auto& cut : cuts) {
    if (cut.type != CutType::Feasibility || cut.phase_uid != src_phase_uid) {
      continue;
    }
    LoopFeasibilityCut fc {
        .iteration = static_cast<int>(cut.iteration_index),
        .scene = static_cast<int>(cut.scene_uid),
        .row = static_cast<int>(cut.row),
        .rhs = cut.rhs,
    };
    double activity = 0.0;
    for (const auto& [col, coef] : cut.coefficients) {
      const auto it = std::ranges::find(links, col, &StateVarLink::source_col);
      if (it == links.end()) {
        ++fc.unknown_columns;
        fc.names.push_back(std::format("col{}", static_cast<int>(col)));
      } else {
        activity += coef * link_trial_value(*it);
        fc.names.push_back(smfd_link_name(*it));
      }
      fc.coefficients.push_back(coef);
    }
    fc.activity = activity;
    fc.violated =
        activity < cut.rhs - (1e-6 * std::max(1.0, std::abs(cut.rhs)));
    out.push_back(std::move(fc));
  }
  return out;
}

}  // namespace

auto aperture_trial_state(std::span<const StateVarLink> links)
    -> std::vector<LoopStateValue>
{
  return smfd_trial_state_impl(links);
}

void SDDPMethod::configure_failure_dumps()
{
  constexpr std::uint64_t mib = std::uint64_t {1} << 20U;
  m_dump_writer_->configure(SddpDumpConfig {
      .log_directory = m_options_.log_directory,
      .aperture_mode = m_options_.aperture_failure_dump,
      .max_dumps = std::max(0, m_options_.aperture_failure_dump_max),
      .loop_after = m_options_.infeasibility_dump_after,
      .loop_factor = m_options_.infeasibility_dump_factor,
      .loop_keep = std::max(1, m_options_.infeasibility_dump_keep),
      .loop_max_bytes = static_cast<std::uint64_t>(
                            std::max(0, m_options_.infeasibility_dump_max_mb))
          * mib,
      .loop_iis = m_options_.infeasibility_dump_iis,
  });
  (*m_aperture_failure_stats_).reset();
}

std::optional<std::filesystem::path> SDDPMethod::count_infeasibility(
    std::string_view pass,
    SceneIndex scene_index,
    PhaseIndex phase_index,
    IterationIndex iteration_index,
    int aperture_uid,
    LinearInterface& li,
    std::span<const StateVarLink> links) noexcept
{
  try {
    if (!phase_index) {
      return std::nullopt;  // phase 0 has no incoming state
    }
    const int m = static_cast<int>(links.size());
    const auto count = m_dump_writer_->loop_event(
        pass,
        static_cast<int>(gtopt::uid_of(iteration_index)),
        static_cast<int>(uid_of(scene_index)),
        static_cast<int>(uid_of(phase_index)),
        aperture_uid,
        m);
    if (!count) {
      return std::nullopt;
    }
    const auto src_phase_uid = uid_of(previous(phase_index));
    const LoopDumpContent content {
        .li = &li,
        .trial_state = smfd_trial_state_impl(links),
        .feasibility_cuts = smfd_feasibility_cuts(
            m_cut_store_.at(scene_index).cuts(), src_phase_uid, links),
    };
    return m_dump_writer_->dump_loop(
        InfeasibilityLoopRecord {
            .pass = std::string {pass},
            .iteration = static_cast<int>(gtopt::uid_of(iteration_index)),
            .scene = static_cast<int>(uid_of(scene_index)),
            .phase = static_cast<int>(uid_of(phase_index)),
            .aperture = aperture_uid,
            .count = *count,
            .state_dimension = m,
            .threshold = m_dump_writer_->loop_threshold(m),
            .solver = std::string {li.solver_name()},
        },
        content);
  } catch (const std::exception& e) {
    try {
      SPDLOG_WARN("SDDP: infeasibility-loop bookkeeping failed: {}", e.what());
    } catch (...) {  // NOLINT(bugprone-empty-catch)
    }
  } catch (...) {  // NOLINT(bugprone-empty-catch)
  }
  return std::nullopt;
}

void SDDPMethod::add_source_elastic_to_loop_dump(
    const std::filesystem::path& dir,
    IterationIndex iteration_index,
    SceneIndex scene_index,
    LinearInterface& elastic,
    std::span<const SparseRow> cut_rows,
    std::span<const StateVarLink> links) noexcept
{
  try {
    std::vector<LoopFeasibilityCut> cuts;
    cuts.reserve(cut_rows.size());
    for (const auto& row : cut_rows) {
      LoopFeasibilityCut fc {
          .iteration = static_cast<int>(gtopt::uid_of(iteration_index)),
          .scene = static_cast<int>(uid_of(scene_index)),
          .row = -1,  // not installed yet when recorded
          .rhs = row.lowb,
      };
      double activity = 0.0;
      for (const auto& [col, coef] : row.cmap) {
        const auto it =
            std::ranges::find(links, col, &StateVarLink::source_col);
        if (it == links.end()) {
          ++fc.unknown_columns;
          fc.names.push_back(std::format("col{}", static_cast<int>(col)));
        } else {
          activity += coef * link_trial_value(*it);
          fc.names.push_back(smfd_link_name(*it));
        }
        fc.coefficients.push_back(coef);
      }
      fc.activity = activity;
      fc.violated =
          activity < row.lowb - (1e-6 * std::max(1.0, std::abs(row.lowb)));
      cuts.push_back(std::move(fc));
    }
    m_dump_writer_->add_source_elastic(dir, elastic, std::move(cuts));
  } catch (...) {  // NOLINT(bugprone-empty-catch)
  }
}

}  // namespace gtopt
