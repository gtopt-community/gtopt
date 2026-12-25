/**
 * @file      transport_law.hpp
 * @brief     Per-carrier transport law of a carrier link (compile-time)
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every network moves its carrier by its own physics: Kirchhoff on the
 * electric grid, the gas-flow law (Weymouth, line-pack) on gas and
 * hydrogen pipes, losses and filtrations on waterways, simple
 * capacity-limited transport for liquid fuels moved by truck, pipeline
 * or ship.  ``CarrierLinkLP`` owns only what all of them share — the
 * flow column, its bounds and cost, the capacity columns and the
 * incidence into the two node balance rows — and asks the carrier's
 * **transport law** for the rest.
 *
 * The law is looked up from the carrier, never passed by the user of
 * the template:
 *
 * ```cpp
 * using Law = transport_law_t<NodeLP::Element::carrier>;
 * ```
 *
 * so a link can never be given another carrier's physics, and a
 * carrier without a ``transport_law`` specialisation cannot have links
 * at all (the primary template is declared, not defined).  Families
 * share one implementation where the physics is the same (diesel, fuel
 * oil and LNG by truck share ``SimpleTransport``; natural gas and
 * hydrogen will share a gas-flow law parametrised by the fluid).
 *
 * A law is a type with static hooks called by ``CarrierLinkLP`` at
 * fixed points of the build, so the extra columns and rows of a law
 * land at the same place for every link of that carrier:
 *
 *   * ``add_rows(link, sc, scenario, stage, lp, flow_cols)`` — after the
 *     flow columns of a (scenario, stage) cell are created and stamped
 *     into the node rows.
 *
 * @see carrier_link_lp.hpp
 */

#pragma once

#include <gtopt/carrier.hpp>

namespace gtopt
{

/// Transport law of carrier @p C.  Declared only: each carrier that
/// may have links specialises it.
template<Carrier C>
struct transport_law;

/// The transport law type of carrier @p C.
template<Carrier C>
using transport_law_t = typename transport_law<C>::type;

/// True when carrier @p C has a transport law (and so may have links).
template<Carrier C>
concept HasTransportLaw = requires { typename transport_law<C>::type; };

/**
 * @brief Simple capacity-limited transport (trucks, pipelines, ships).
 *
 * The flow is bounded by ``[fmin, fmax]`` and the link capacity, priced
 * per unit moved and delivered with an efficiency — all handled by the
 * link base.  The law adds no row of its own.
 */
struct SimpleTransport
{
  static constexpr const char* name = "simple_transport";

  template<typename LinkLP, typename... Args>
  static constexpr bool add_rows(const LinkLP& /*link*/,
                                 Args&&... /*args*/) noexcept
  {
    return true;
  }
};

template<>
struct transport_law<Carrier::Diesel>
{
  using type = SimpleTransport;
};

/// Fuel oil N°6 moves by heated tanker truck, pipeline or ship: capacity
/// in m³/h, freight in $/m³ — the same simple transport as diesel
/// (an internal design note §0).
template<>
struct transport_law<Carrier::FuelOil>
{
  using type = SimpleTransport;
};

/// Coal moves by conveyor, rail, truck or ship: capacity in t/h, freight
/// in $/t.  Grades travel on separate grade-tagged routes.
template<>
struct transport_law<Carrier::Coal>
{
  using type = SimpleTransport;
};

}  // namespace gtopt
