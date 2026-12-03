/**
 * @file      sddp_cut_io_internal.hpp
 * @brief     Internal helpers shared by sddp_cut_io split TUs.
 * @date      2026-04-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Not part of the public gtopt API — these helpers are shared between
 * the sibling translation units that implement the cut persistence
 * pipeline:
 *   * source/sddp_cut_io.cpp        — UID maps, helpers
 *   * source/sddp_cut_parquet.cpp   — Parquet save / load (single canonical
 *                                     format for internal SDDP cuts)
 *   * source/sddp_boundary_cuts.cpp — boundary (future-cost) cuts loaded
 *                                     from PLP-compatible CSV
 *
 * `is_final_state_col` lives in the public header
 * `<gtopt/sddp_cut_io.hpp>` (it has unit tests).
 *
 * External callers should include `<gtopt/sddp_cut_io.hpp>` instead.
 * This header lives in `include/gtopt/` only because the build system
 * does not search `source/` for headers; it is namespaced under
 * `gtopt::detail` to mark its internal nature.
 */

#pragma once

#include <format>
#include <iterator>
#include <ostream>
#include <stdexcept>
#include <string_view>
#include <unordered_map>

#include <gtopt/as_label.hpp>
#include <gtopt/fmap.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/map_reserve.hpp>
#include <gtopt/sddp_cut_store.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/uid.hpp>
#include <gtopt/utils.hpp>

namespace gtopt::detail
{

/// Compact reverse map from ColIndex to state variable identity.
struct ColKeyInfo
{
  std::string_view class_name;
  std::string_view col_name;
  Uid uid {unknown_uid};
};

using ColKeyMap = std::unordered_map<ColIndex, ColKeyInfo>;

/// Build a ColIndex → (class_name, col_name, uid) reverse map from the
/// state variables registered for a given (scene, phase).
[[nodiscard]] inline auto build_col_key_map(const SimulationLP& sim,
                                            SceneIndex si,
                                            PhaseIndex pi) -> ColKeyMap
{
  ColKeyMap map;
  map_reserve(map, sim.state_variables(si, pi).size());
  for (const auto& [key, svar] : sim.state_variables(si, pi)) {
    map.try_emplace(svar.col(),
                    ColKeyInfo {
                        .class_name = key.class_name,
                        .col_name = key.col_name,
                        .uid = key.uid,
                    });
  }
  return map;
}

}  // namespace gtopt::detail
