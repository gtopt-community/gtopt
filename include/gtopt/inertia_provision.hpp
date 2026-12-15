/**
 * @file      inertia_provision.hpp
 * @brief     Defines InertiaProvision – generator contribution to an inertia
 *            zone
 * @date      2026-04-13
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines the InertiaProvision structure which specifies how a
 * synchronous generator contributes inertia to one or more inertia zones.
 *
 * The provision creates a variable r_inertia in [0, provision_max] with
 * a downward coupling constraint: p >= r_inertia (the generator must be
 * producing at least the inertia provision).
 *
 * The effectiveness factor (provision_factor) converts the MW provision
 * into MWs of inertia: FE = H * S / Pmin [MWs/MW].  The user may
 * specify either:
 * - `inertia_constant` (H [s]) + `rated_power` (S [MVA]) — the LP class
 *   computes FE = H * S / Pmin automatically.  Each field falls back to
 *   the linked Generator's (`Generator.inertia_constant` /
 *   `Generator.rated_power`, the unit's source of truth) when unset
 *   here; see `effective_inertia`.
 * - `provision_factor` directly [MWs/MW].
 *
 * Pmin is the unit's committed minimum: max(Generator.pmin,
 * Commitment.pmin) with a Commitment, else Generator.pmin.  It is also
 * the default `provision_max`.  When it is 0 both defaults fall back to
 * the generator's Pmax.
 *
 * When a Commitment exists for the same generator, the coupling
 * (p >= Pmin*u) already ensures r_inertia → 0 when u = 0.
 * When relaxed (u continuous), this gives PLP's Model B automatically.
 *
 * @see InertiaZone for zone-level requirements
 * @see InertiaProvisionLP for the LP formulation
 */

#pragma once

#include <gtopt/generator.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>
#include <gtopt/single_id.hpp>

namespace gtopt
{

/**
 * @struct InertiaProvision
 * @brief Generator contribution to inertia zone(s)
 *
 * Links a @ref Generator to one or more @ref InertiaZone entries and
 * defines the provision parameters.
 */
struct InertiaProvision
{
  /// Canonical class-name constant used in LP row labels and config
  /// fields like `VariableScale::class_name`.  Single source of truth —
  /// `InertiaProvisionLP` exposes no separate `ClassName` member;
  /// callers reach the constant via `InertiaProvision::class_name`
  /// directly (or `InertiaProvisionLP::Element::class_name` in generic
  /// contexts).
  static constexpr LPClassName class_name {"InertiaProvision"};

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status

  SingleId generator {unknown_uid};  ///< FK to the providing generator
  Array<SingleId> inertia_zones {};  ///< Typed array of InertiaZone IDs / names

  OptReal inertia_constant {};  ///< Machine inertia constant H [seconds];
                                ///< unset inherits Generator.inertia_constant
  OptReal rated_power {};  ///< Rated apparent power S [MVA]; unset inherits
                           ///< Generator.rated_power

  OptTBRealFieldSched provision_max {};  ///< Max inertia provision [MW]
  OptTBRealFieldSched
      provision_factor {};  ///< Effectiveness factor FE [MWs/MW] —
                            ///< per-(stage, block); accepts a scalar
                            ///< (broadcasts), a 2-D nested array, or
                            ///< a file-backed schedule.
  OptTBRealFieldSched cost {};  ///< Provision cost [$/MW] —
                                ///< per-(stage, block).
};

/// Effective inertia data of one provision: each field is the
/// provision's own value when set, otherwise the linked Generator's
/// (the unit's source of truth).  `inherited_*` records the origin for
/// diagnostics — the V3 coherence message names it ("inherited from
/// Generator" vs "set on InertiaProvision").
struct EffectiveInertia
{
  OptReal inertia_constant {};  ///< H [s] (effective)
  OptReal rated_power {};  ///< S [MVA] (effective)
  bool inherited_h {false};  ///< H came from the Generator
  bool inherited_s {false};  ///< S came from the Generator
};

/// The effective `(H, S)` of @p provision: a set field wins; an unset
/// field inherits @p generator's.  Both unset → both nullopt (the
/// provision contributes no H·S term; a set `provision_factor` still
/// applies).
[[nodiscard]] inline EffectiveInertia effective_inertia(
    const InertiaProvision& provision, const Generator& generator) noexcept
{
  EffectiveInertia out;
  out.inertia_constant = provision.inertia_constant.or_else(
      [&] { return generator.inertia_constant; });
  out.inherited_h = !provision.inertia_constant.has_value()
      && generator.inertia_constant.has_value();
  out.rated_power =
      provision.rated_power.or_else([&] { return generator.rated_power; });
  out.inherited_s =
      !provision.rated_power.has_value() && generator.rated_power.has_value();
  return out;
}

}  // namespace gtopt
