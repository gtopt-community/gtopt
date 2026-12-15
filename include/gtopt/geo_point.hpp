/**
 * @file      geo_point.hpp
 * @brief     Optional geographic metadata (WGS84 positions) of elements
 * @date      Fri Dec  4 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Coordinate convention of every gtopt geo field:
 *
 * - WGS84 geographic coordinates (EPSG:4326) in decimal degrees;
 * - `lat` in [-90, 90], north positive; `lon` in [-180, 180], east
 *   positive (Chile: lat ≈ -17..-56, lon ≈ -66..-76);
 * - point elements (bus, generator, demand, battery, capacitor,
 *   reservoir, junction, turbine) carry optional `lat` / `lon`; an
 *   element without them is drawn at its bus;
 * - a line carries optional `waypoints` (its route / trace): the
 *   interior vertices from `bus_a` to `bus_b`, in that order (the
 *   endpoints are the bus positions; straight segment when empty).
 *   Each vertex is a plain point or a transmission tower
 *   (`kind: "tower"`, with optional `name`, `elevation`,
 *   `structure_type`, `attachment`, `structure_height`), so the route
 *   lists bends, towers, or a mix.  List order is the tower sequence
 *   (DLR `seq`): consecutive towers bound one span.  The tower fields
 *   carry the names of the DLR tower model (`dlr2gtopt._spans.Tower`).
 * - `elevation` is the GROUND elevation above mean sea level (geoid,
 *   EGM2008), not the RFC 7946 ellipsoidal height; heights above ground
 *   (`attachment`, `structure_height`) are never summed into it.
 *
 * Geo fields are pure metadata for maps and exports (GUI map view,
 * GeoJSON / KMZ).  No LP code reads them: a case solves to the same LP
 * with or without them.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <optional>
#include <span>

#include <gtopt/basic_types.hpp>
#include <gtopt/enum_option.hpp>

namespace gtopt
{

/// What a line waypoint is (`GeoPoint::kind`).
enum class GeoPointKind : std::uint8_t
{
  point = 0,  ///< plain vertex of the trace (bend); the default
  tower = 1,  ///< transmission tower / structure
};

inline constexpr auto geo_point_kind_entries =
    std::to_array<EnumEntry<GeoPointKind>>({
        {.name = "point", .value = GeoPointKind::point},
        {.name = "tower", .value = GeoPointKind::tower},
    });

[[nodiscard]] constexpr auto enum_entries(GeoPointKind /*tag*/) noexcept
{
  return std::span {geo_point_kind_entries};
}

/// One WGS84 position [decimal degrees] of a line route (`waypoints`):
/// a plain point or a tower.  A bare `{"lat", "lon"}` is a point.  Pure
/// metadata (maps, exports, DLR cross-checks): no LP code reads it.
struct GeoPoint
{
  Real lat {0.0};  ///< Latitude [deg], -90..90 (north positive)
  Real lon {0.0};  ///< Longitude [deg], -180..180 (east positive)
  /// `"point"` (unset) or `"tower"`; any other value fails validation.
  OptName kind {};
  /// Tower number / ref as in the operator's tower list (e.g. CEN
  /// Infotécnica; OSM `ref`, CIM `IdentifiedObject.name`).
  OptName name {};
  /// Ground elevation at the vertex [m a.s.l., geoid EGM2008] (DLR
  /// `Tower.elevation`).
  OptReal elevation {};
  /// Structure type code (e.g. "22AD+3"; OSM `design:ref`, CIM
  /// `Tower.constructionKind`, DLR `Tower.structure_type`).
  OptName structure_type {};
  /// Conductor attachment height above ground [m], >= 0 (DLR
  /// `Tower.attachment`).
  OptReal attachment {};
  /// Total structure height above ground [m], >= 0 (OSM `height`, CIM
  /// `Structure.height`).
  OptReal structure_height {};

  /// Kind, defaulting to point; nullopt for an unknown `kind` string.
  [[nodiscard]] constexpr std::optional<GeoPointKind> point_kind() const
  {
    return kind ? enum_from_name<GeoPointKind>(*kind)
                : std::optional {GeoPointKind::point};
  }

  [[nodiscard]] constexpr bool is_tower() const
  {
    return point_kind() == GeoPointKind::tower;
  }

  [[nodiscard]] constexpr bool operator==(const GeoPoint&) const = default;
};

/// True when (lat, lon) is a valid WGS84 position in decimal degrees.
[[nodiscard]] constexpr bool is_valid_geo(Real lat, Real lon) noexcept
{
  return lat >= -90.0 && lat <= 90.0 && lon >= -180.0 && lon <= 180.0;
}

/// True when @p p is a valid WGS84 position.
[[nodiscard]] constexpr bool is_valid_geo(const GeoPoint& p) noexcept
{
  return is_valid_geo(p.lat, p.lon);
}

/// Initial great-circle bearing from @p a to @p b [deg from North,
/// 0..360) — the convention of `dlr2gtopt._spans.bearing_deg`.
[[nodiscard]] inline Real geo_bearing_deg(const GeoPoint& a,
                                          const GeoPoint& b) noexcept
{
  constexpr Real deg = std::numbers::pi / 180.0;
  const Real p1 = a.lat * deg;
  const Real p2 = b.lat * deg;
  const Real dl = (b.lon - a.lon) * deg;
  const Real y = std::sin(dl) * std::cos(p2);
  const Real x = (std::cos(p1) * std::sin(p2))
      - (std::sin(p1) * std::cos(p2) * std::cos(dl));
  const Real bearing = std::atan2(y, x) / deg;
  return std::fmod(bearing + 360.0, 360.0);
}

/// Smallest angle between two span AXES [deg, 0..90]: a span has an
/// axis, not a direction, so bearings are compared modulo 180.
[[nodiscard]] inline Real axis_angle_diff_deg(Real a, Real b) noexcept
{
  const Real d = std::fmod(std::fabs(a - b), 180.0);
  return std::min(d, 180.0 - d);
}

}  // namespace gtopt
