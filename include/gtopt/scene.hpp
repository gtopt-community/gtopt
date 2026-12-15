/**
 * @file      scene.hpp
 * @brief     Scene data structure for grouping scenarios
 * @date      Wed Mar 26 12:11:10 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines the Scene struct, which groups a contiguous range
 * of scenarios within a simulation.
 */

#pragma once

#include <gtopt/basic_types.hpp>
#include <gtopt/uid.hpp>

namespace gtopt
{

struct Scene
{
  Uid uid {unknown_uid};
  OptName name;
  OptBool active;

  Size first_scenario {0};
  Size count_scenario {std::dynamic_extent};

  /// SDDP cut-sharing group of the scene (`cut_sharing_mode = one_phi |
  /// exchangeable`).  Scenes with the same value are declared
  /// EXCHANGEABLE: from every phase t >= 1 on they face the same future
  /// (identical scenario-indexed data wherever no backward aperture
  /// overwrites it, identical per-scene boundary cuts, proportional
  /// in-scene scenario probabilities), so a cut of one is valid for the
  /// other.  Written by the converters (plp2gtopt, sddp2gtopt,
  /// gtopt_daily) from their source data; verified against the input
  /// before the LP is built (`check_scene_exchangeability_input`), which
  /// fills it in when no scene declares it.  Any integer label; only
  /// equality matters.  Unset on every scene = computed from the input.
  OptInt exchange_group {};

  static constexpr std::string_view class_name = "scene";

  [[nodiscard]] constexpr auto is_active() const noexcept
  {
    return active.value_or(true);
  }
};

using SceneUid = UidOf<Scene>;
using SceneIndex = StrongPositionIndexType<Scene>;
using OptSceneIndex = std::optional<SceneIndex>;

/// @brief First scene index — the canonical root scene used when
/// boundary cuts and column-name maps are built scene-independently.
[[nodiscard]] constexpr auto first_scene_index() noexcept -> SceneIndex
{
  return SceneIndex {0};
}

/// @brief Next scene index (scene_index + 1), preserving strong type.
[[nodiscard]] constexpr auto next(SceneIndex scene_index) noexcept -> SceneIndex
{
  return ++scene_index;
}

/// @brief Previous scene index (scene_index - 1), preserving strong type.
[[nodiscard]] constexpr auto previous(SceneIndex scene_index) noexcept
    -> SceneIndex
{
  return --scene_index;
}

}  // namespace gtopt
