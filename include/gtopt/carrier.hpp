/**
 * @file      carrier.hpp
 * @brief     Energy-carrier tag for ``Node<>`` templated balance nodes
 * @date      Fri May 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Defines the ``Carrier`` enum used as the template parameter for the
 * generic ``Node<C>`` balance-node template (see ``node.hpp``).  The
 * enum is the single source of truth for which energy carrier a node
 * (and any storage / generator / converter attached to it) operates
 * on.  Cross-carrier wiring is rejected at compile time by the C++
 * type system — there are no runtime ``carrier`` string compares.
 *
 * Reserved values:
 *   * ``Electric`` — the legacy ``Bus`` class will be refactored to
 *     ``Node<Carrier::Electric>`` in a follow-up pass.
 *   * ``Water``    — the legacy ``Junction`` class will be refactored
 *     to ``Node<Carrier::Water>`` in a follow-up pass.
 *
 * New carriers (``Hydrogen``, ``Thermal``) get their own typed
 * ``HydrogenNode`` / ``ThermalNode`` concrete classes that inherit
 * from the generic template — see ``hydrogen_node.hpp`` and
 * ``thermal_node.hpp``.
 */

#pragma once

#include <array>
#include <concepts>
#include <cstdint>
#include <span>
#include <string_view>

#include <gtopt/enum_option.hpp>

namespace gtopt
{

/// Energy carrier tag.  Each value identifies a distinct balance
/// network: an electric grid (MW_e), a water cascade (m³/s), a
/// thermal stream (MW_th), a hydrogen network (kg_H₂ ≡ MWh_LHV), a
/// diesel supply chain (m³) or a coal supply chain (t).
/// Carriers do not mix — a ``Generator`` on a ``Carrier::Thermal``
/// node cannot supply a ``Demand`` on a ``Carrier::Electric`` node
/// except through an explicit ``Converter``.
enum class Carrier : std::uint8_t
{
  Electric = 0,  ///< Electricity (MW_e).  Reserved for future Bus refactor.
  Water = 1,  ///< Water flow (m³/s).  Reserved for future Junction refactor.
  Hydrogen = 2,  ///< Hydrogen energy (MWh_LHV); 1 kg-H₂ ≈ 33.3 kWh-LHV.
  Thermal = 3,  ///< Thermal energy (MW_th).  CSP / district heat.
  Ammonia = 4,  ///< Ammonia energy (MWh_LHV); 1 kg-NH₃ ≈ 5.17 kWh-LHV.
                ///< Long-term H₂ carrier (Haber-Bosch synthesis,
                ///< NH₃ cracking back to H₂ for end-use).  Easier to
                ///< liquefy (-33 °C @ 1 atm) and ship than H₂.
  Diesel = 5,  ///< Diesel oil (m³ at 15 °C).  A physical-volume carrier:
               ///< tanks, trucks and terminals are limited in m³; energy
               ///< enters only at the burner (heat rate in m³/MWh).
  Coal = 6,  ///< Coal (tonnes).  Physical-mass carrier: stockpiles,
             ///< conveyors and ships are limited in t; grades (heating
             ///< value, sulfur, emissions per t) are a property of the
             ///< coal node (``CoalGrade``) and blend at the burner.
  // 7, 8: reserved (LNG and gas stay on LngTerminal / GasNode).
  Firewood = 9,  ///< Firewood / leña (tonnes as received, at the stated
                 ///< reference moisture of the case).  Thermal-use fuel:
                 ///< supply, demand and stoves (``CarrierConverter`` into
                 ///< a ``ThermalNode``); biomass plants draw it through a
                 ///< ``FirewoodGeneratorLink``.
  Lpg = 10,  ///< Liquefied petroleum gas (GLP, tonnes).  Thermal-use fuel.
  Kerosene = 11,  ///< Kerosene / parafina (m³ at 15 °C).  Thermal-use fuel.
  FuelOil = 13,  ///< Fuel oil N°6 (m³, heated storage).  Physical-volume
                 ///< carrier like diesel: heated tanks, dedicated
                 ///< tankers and fuel-oil-configured burners keep it a
                 ///< distinct carrier, never a fuel-type tag on diesel
                 ///< (an internal design note §0, §2).
  /// Generic energy commodity (any unit the case chooses: PJ, MWh,
  /// passenger-km, ...).  One ``CommodityNode`` per commodity — e.g.
  /// the OSeMOSYS / TIMES ``FUEL`` set (crude oil, diesel, coal,
  /// uranium) and energy-service demands (heating, lighting,
  /// transport).  Commodities never mix except through a
  /// ``CarrierProcess`` or ``CarrierConverter``.  The value 12 leaves
  /// room for the typed fuel carriers of the carrier roadmap.
  Commodity = 12,
};

/// Human-readable name of a carrier (for diagnostics / error
/// messages).  Returned as a ``std::string_view`` so it can be used
/// in ``std::format`` calls without allocation.
[[nodiscard]] constexpr std::string_view to_string(Carrier c) noexcept
{
  switch (c) {
    case Carrier::Electric:
      return "electric";
    case Carrier::Water:
      return "water";
    case Carrier::Hydrogen:
      return "hydrogen";
    case Carrier::Thermal:
      return "thermal";
    case Carrier::Ammonia:
      return "ammonia";
    case Carrier::Diesel:
      return "diesel";
    case Carrier::Coal:
      return "coal";
    case Carrier::Firewood:
      return "firewood";
    case Carrier::Lpg:
      return "lpg";
    case Carrier::Kerosene:
      return "kerosene";
    case Carrier::FuelOil:
      return "fuel_oil";
    case Carrier::Commodity:
      return "commodity";
  }
  return "unknown";
}

/// NamedEnum table — lets ``Carrier`` round-trip through JSON via
/// ``json_string_enum<>``.  See ``enum_option.hpp`` for the framework.
inline constexpr auto carrier_entries = std::to_array<EnumEntry<Carrier>>({
    {.name = "electric", .value = Carrier::Electric},
    {.name = "water", .value = Carrier::Water},
    {.name = "hydrogen", .value = Carrier::Hydrogen},
    {.name = "thermal", .value = Carrier::Thermal},
    {.name = "ammonia", .value = Carrier::Ammonia},
    {.name = "diesel", .value = Carrier::Diesel},
    {.name = "coal", .value = Carrier::Coal},
    {.name = "firewood", .value = Carrier::Firewood},
    {.name = "lpg", .value = Carrier::Lpg},
    {.name = "kerosene", .value = Carrier::Kerosene},
    {.name = "fuel_oil", .value = Carrier::FuelOil},
    {.name = "commodity", .value = Carrier::Commodity},
});

[[nodiscard]] constexpr auto enum_entries(Carrier) noexcept
{
  return std::span {carrier_entries};
}

/// True iff element type @p E and node type @p N both declare a
/// ``static constexpr Carrier carrier`` and it is the same carrier.
/// The carrier templates (link, supply, demand, generator link)
/// ``static_assert`` it, so a diesel route on a hydrogen node, or any
/// element on a node without a carrier tag, is ill-formed at compile
/// time.
template<typename E, typename N>
concept SameCarrier = requires {
  { E::carrier } -> std::convertible_to<Carrier>;
  { N::carrier } -> std::convertible_to<Carrier>;
} && (E::carrier == N::carrier);

}  // namespace gtopt
