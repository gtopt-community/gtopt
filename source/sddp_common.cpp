/**
 * @file      sddp_common.cpp
 * @brief     Out-of-line implementations for SDDP common helpers
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Hosts non-template, non-inline-friendly bodies that would otherwise
 * inflate every translation unit including `sddp_common.hpp`
 * (`PhaseGridRecorder` carries a `std::mutex` + `std::map` + JSON
 * formatting; keeping the bodies in the header would force every
 * caller to pull in `<format>`, `<map>`, `<mutex>` indirectly).
 */

#include <algorithm>
#include <format>
#include <string>
#include <utility>

#include <gtopt/sddp_common.hpp>

namespace gtopt
{

void PhaseGridRecorder::record(IterationUid iteration_uid,
                               SceneUid scene_uid,
                               PhaseUid phase_uid,
                               GridCell state)
{
  const auto key = Key {
      .iteration_uid = iteration_uid,
      .scene_uid = scene_uid,
  };
  const char ch = static_cast<char>(state);
  const std::scoped_lock lock(m_mutex_);
  auto& cells = m_rows_[key];
  // No arithmetic on the UID — the inner map is keyed on PhaseUid
  // directly.  Higher-priority states win on subsequent writes
  // (`std::max` on the underlying char which is ordered by GridCell
  // priority).
  auto [it, inserted] = cells.try_emplace(phase_uid, ch);
  if (!inserted) {
    it->second = std::max(it->second, ch);
  }
}

StatusPhaseGrid PhaseGridRecorder::to_status() const
{
  const std::scoped_lock lock(m_mutex_);
  StatusPhaseGrid grid;
  grid.rows.reserve(m_rows_.size());
  for (const auto& [key, cells] : m_rows_) {
    // `cells` is a UID-keyed object — one entry per recorded PhaseUid, no
    // UID arithmetic anywhere.  The inner `std::map<PhaseUid, char>`
    // iterates in sorted-UID order, so the object keeps a stable column
    // ordering for any consumer that renders the row positionally (the
    // TUI, `scripts/run_gtopt/_tui.py::load_from_status`).
    StatusPhaseGridRow row {
        .i = value_of(key.iteration_uid),
        .s = value_of(key.scene_uid),
    };
    row.cells.reserve(cells.size());
    for (const auto& [uid, ch] : cells) {
      row.cells.emplace_back(std::to_string(value_of(uid)), std::string(1, ch));
    }
    grid.rows.push_back(std::move(row));
  }
  return grid;
}

bool PhaseGridRecorder::empty() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_rows_.empty();
}

}  // namespace gtopt
