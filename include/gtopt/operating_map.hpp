/**
 * @file      operating_map.hpp
 * @brief     OperatingMap: an n-D table of conversion values over state axes
 * @date      Mon Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * An ``OperatingMap`` attaches a table to a host conversion element (the
 * first host is ``CarrierProcess``).  The table is defined over *state
 * axes* (``t_gen_c``, ``t_cond_c``, ...) and gives *conversion values*
 * (``cop``, ``q_cap_kw``, ...).  Each host flow bound to a value takes
 * ``value × factor`` as its ratio:
 *
 *     withdrawal of flow f = r_f(s_b) · factor_f · activity
 *
 * where ``s_b`` is the state of block ``b``.  The ``formulation`` turns
 * the table into LP terms (an internal design note):
 *
 * - ``fixed``: the value at the ``reference`` state, a constant ratio;
 * - ``indexed``: every axis is a ``schedule`` (per-block data), so the
 *   ratio is the table interpolated at the block's state;
 * - ``modes``: every ``choice`` point (after slicing the ``schedule``
 *   axes per block) becomes one mode of the host, with time sharing.
 *
 * Hydro hosts (``host_class`` ``turbine`` / ``pump``, stage 6 of the
 * design): one ``attribute`` axis on a reservoir volume (and optionally
 * a ``load`` axis on the unit's own flow) gives the production factor
 * (turbine) or the pump factor (pump) as a table of points:
 *
 * - ``fixed``: the factor at the axes' ``reference``, a constant;
 * - ``iterative``: the factor at the volume ``V = (vini + vfin) / 2`` of
 *   the last solve, rewritten by ``update_lp`` (as RPF ``iterative``);
 * - ``taylor`` (turbine): the first-order plane of ``pf(V)·q`` on the
 *   reservoir's ``eini`` / ``efin`` columns plus the guard row
 *   ``gen ≤ eff·pf_max·q`` (as RPF ``taylor``), so stored water carries
 *   its marginal head value into the duals and the SDDP cuts.
 *
 * Later stages add ``hull``, ``mccormick``, ``sos2``, ``simplex`` and
 * ``select``.
 *
 * ### JSON example (data from AMPL params, see user-constraints.md §9)
 *
 * ```json
 * {"uid": 1, "name": "ads_map", "host": "ads",
 *  "axes": [{"name": "t_gen_c", "unit": "degC", "source": "schedule",
 *            "value": 50.41},
 *           {"name": "t_cond_c", "unit": "degC", "source": "schedule",
 *            "value": [[24.2, 25.1]]}],
 *  "values": [{"name": "q_over_cop_kw", "unit": "kW/unit",
 *              "param": "param:q_over_cop"}],
 *  "flows": [{"flow": "inputs[0]", "value": "q_over_cop_kw",
 *             "factor": 0.001}],
 *  "formulation": "indexed"}
 * ```
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>
#include <gtopt/single_id.hpp>

namespace gtopt
{

/// Where an axis takes its value from (design §1).
enum class MapAxisSource : uint8_t
{
  schedule = 0,  ///< Per-block data (`MapAxis::value`)
  choice = 1,  ///< A free operating decision (time-shared modes)
  load = 2,  ///< The host's own activity (stage 3)
  node_quality = 3,  ///< A node quality level (stage 4)
  attribute = 4,  ///< Any LP column the AMPL registry names (stage 5)
};

inline constexpr auto map_axis_source_entries =
    std::to_array<EnumEntry<MapAxisSource>>({
        {.name = "schedule", .value = MapAxisSource::schedule},
        {.name = "choice", .value = MapAxisSource::choice},
        {.name = "load", .value = MapAxisSource::load},
        {.name = "node_quality", .value = MapAxisSource::node_quality},
        {.name = "attribute", .value = MapAxisSource::attribute},
    });

[[nodiscard]] constexpr auto enum_entries(MapAxisSource /*tag*/) noexcept
{
  return std::span {map_axis_source_entries};
}

/// How the table enters the LP (design §4.2).
enum class MapFormulation : uint8_t
{
  fixed = 0,
  indexed = 1,
  modes = 2,
  hull = 3,
  mccormick = 4,
  sos2 = 5,
  simplex = 6,
  select = 7,
  iterative = 8,
  taylor = 9,
};

inline constexpr auto map_formulation_entries =
    std::to_array<EnumEntry<MapFormulation>>({
        {.name = "fixed", .value = MapFormulation::fixed},
        {.name = "indexed", .value = MapFormulation::indexed},
        {.name = "modes", .value = MapFormulation::modes},
        {.name = "hull", .value = MapFormulation::hull},
        {.name = "mccormick", .value = MapFormulation::mccormick},
        {.name = "sos2", .value = MapFormulation::sos2},
        {.name = "simplex", .value = MapFormulation::simplex},
        {.name = "select", .value = MapFormulation::select},
        {.name = "iterative", .value = MapFormulation::iterative},
        {.name = "taylor", .value = MapFormulation::taylor},
    });

[[nodiscard]] constexpr auto enum_entries(MapFormulation /*tag*/) noexcept
{
  return std::span {map_formulation_entries};
}

/// The element class an OperatingMap is attached to (`host_class`).
enum class MapHostClass : uint8_t
{
  carrier_process = 0,  ///< `CarrierProcess` flow ratios (default)
  turbine = 1,  ///< `Turbine` production factor [MW/(m³/s)]
  pump = 2,  ///< `Pump` pump factor [MW/(m³/s)]
};

inline constexpr auto map_host_class_entries =
    std::to_array<EnumEntry<MapHostClass>>({
        {.name = "carrier_process", .value = MapHostClass::carrier_process},
        {.name = "turbine", .value = MapHostClass::turbine},
        {.name = "pump", .value = MapHostClass::pump},
    });

[[nodiscard]] constexpr auto enum_entries(MapHostClass /*tag*/) noexcept
{
  return std::span {map_host_class_entries};
}

/// True for a hydro host (`turbine`, `pump`).
[[nodiscard]] constexpr bool is_hydro_host(MapHostClass h) noexcept
{
  return h == MapHostClass::turbine || h == MapHostClass::pump;
}

/// True for the formulations implemented on a host of class @p host:
/// `fixed`, `indexed`, `modes` on a `CarrierProcess`; `fixed`,
/// `iterative`, `taylor` on a `Turbine`; `fixed`, `iterative` on a
/// `Pump` (a `taylor` plane on the pump load would be a free sink of
/// power at a negative price, see PumpLP).
[[nodiscard]] constexpr bool map_formulation_available(
    MapFormulation f,
    MapHostClass host = MapHostClass::carrier_process) noexcept
{
  switch (host) {
    case MapHostClass::turbine:
      return f == MapFormulation::fixed || f == MapFormulation::iterative
          || f == MapFormulation::taylor;
    case MapHostClass::pump:
      return f == MapFormulation::fixed || f == MapFormulation::iterative;
    case MapHostClass::carrier_process:
      break;
  }
  return f == MapFormulation::fixed || f == MapFormulation::indexed
      || f == MapFormulation::modes;
}

/// What a state outside the table's domain does.
enum class MapExtrapolate : uint8_t
{
  error = 0,  ///< Build error naming the block and the value (default)
  clamp = 1,  ///< Clamp each coordinate to its axis range
};

inline constexpr auto map_extrapolate_entries =
    std::to_array<EnumEntry<MapExtrapolate>>({
        {.name = "error", .value = MapExtrapolate::error},
        {.name = "clamp", .value = MapExtrapolate::clamp},
    });

[[nodiscard]] constexpr auto enum_entries(MapExtrapolate /*tag*/) noexcept
{
  return std::span {map_extrapolate_entries};
}

/// Largest number of points of one map (after loading).
inline constexpr std::size_t operating_map_max_points = 4096;

/// Largest number of axes of one map.
inline constexpr std::size_t operating_map_max_axes = 4;

/// Largest number of flow bindings of one map (AMPL `ratio_1..ratio_8`).
inline constexpr std::size_t operating_map_max_flows = 8;

/**
 * @struct MapAxis
 * @brief One state axis of an OperatingMap
 */
struct MapAxis
{
  Name name {};  ///< Axis name (a column of the table)
  OptName source {};  ///< `MapAxisSource` name; default `schedule`
  OptName unit {};  ///< Unit of the coordinate (required, e.g. "degC")
  OptTBRealFieldSched value {};  ///< `schedule` axes: per-block value
  OptName grid {};  ///< Declared grid, `"set:NAME"` (an AMPL numeric set)
  OptReal reference {};  ///< Coordinate of the `fixed` formulation
  /// `attribute` axes: the LP quantity the axis reads.  Hydro hosts:
  /// `reservoir("NAME").vavg` (or a uid, `reservoir(3).vavg`), the
  /// average volume `(eini + efin) / 2` [hm³]; unset = the host's
  /// `main_reservoir`.
  OptName ref {};
};

/**
 * @struct MapValue
 * @brief One value column of an OperatingMap
 */
struct MapValue
{
  Name name {};  ///< Value name (a column of the table)
  OptName unit {};  ///< Unit of the value (required, e.g. "kW/unit")
  OptName param {};  ///< AMPL source, `"param:NAME"` (a multi-dim param)
};

/**
 * @struct MapFlowBinding
 * @brief A host flow whose ratio is a map value
 */
struct MapFlowBinding
{
  Name flow {};  ///< `"inputs[i]"` or `"outputs[i]"` (0-based, host order)
  Name value {};  ///< Name of a `MapValue`
  OptReal factor {};  ///< Ratio = value × factor (default 1)

  [[nodiscard]] constexpr double factor_or_default() const noexcept
  {
    return factor.value_or(1.0);
  }
};

/// Side and position of a host flow named by a `MapFlowBinding`.
struct MapFlowRef
{
  bool output {false};  ///< true: `outputs[index]`, false: `inputs[...]`
  std::size_t index {0};  ///< 0-based position in the host flow list
};

/// Parse `"inputs[i]"` / `"outputs[i]"`; nullopt on any other text.
[[nodiscard]] std::optional<MapFlowRef> parse_map_flow_ref(
    std::string_view text) noexcept;

/**
 * @struct OperatingMap
 * @brief A table of conversion values over state axes, bound to a host
 */
struct OperatingMap
{
  static constexpr LPClassName class_name {"OperatingMap"};

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Operational status (default: active)
  OptName type {};  ///< Optional tag ("chiller_map", ...)

  SingleId host {unknown_uid};  ///< The host element (uid or name)
  /// `MapHostClass` name: `carrier_process` (default), `turbine`, `pump`
  OptName host_class {};

  std::vector<MapAxis> axes {};  ///< State axes, table column order
  std::vector<MapValue> values {};  ///< Value columns
  /// Inline table: one row per point, the axis coordinates first (in
  /// `axes` order) and then the values (in `values` order).  Empty when
  /// the values come from AMPL params (`MapValue::param`).
  std::vector<std::vector<Real>> points {};
  std::vector<MapFlowBinding> flows {};  ///< Host flows bound to values

  OptName formulation {};  ///< `MapFormulation` name; default by sources
  OptName extrapolate {};  ///< `MapExtrapolate` name; default `error`
  OptName capacity_value {};  ///< Value used as per-unit rating
};

/// Host class of @p map (default `carrier_process`); throws on an
/// unknown name.
[[nodiscard]] MapHostClass map_host_class(const OperatingMap& map);

/// True when @p map is attached to the `CarrierProcess` @p uid /
/// @p name (a hydro map never is, whatever its host id).
[[nodiscard]] bool map_hosts_process(const OperatingMap& map,
                                     Uid uid,
                                     std::string_view name);

/// The reservoir an `attribute` axis reference names:
/// `reservoir("NAME").vavg`, `reservoir('NAME').vavg` or
/// `reservoir(UID).vavg`; nullopt for any other text.
[[nodiscard]] std::optional<SingleId> parse_reservoir_axis_ref(
    std::string_view text);

/// Source of @p axis (default `schedule`); throws on an unknown name.
[[nodiscard]] MapAxisSource map_axis_source(const MapAxis& axis);

/// Formulation of @p map: @p override_mode when set, else the map's
/// own, else the default by axis sources (every axis `schedule` →
/// `indexed`; `schedule` and `choice` axes only → `modes`; anything
/// else → `iterative`, not available before stage 5).  Throws on an
/// unknown name.
[[nodiscard]] MapFormulation map_formulation(const OperatingMap& map,
                                             const OptName& override_mode = {});

}  // namespace gtopt
