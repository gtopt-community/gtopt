/**
 * @file      prev_stage_link.hpp
 * @brief     Shared key helpers for cross-phase `_prev` chaining
 *            (`model_options.prev_stage_link = "phase"`)
 * @date      2026-12-13
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * @details
 * Under `PrevStageLink::phase` a user-constraint `<attr>_prev` term at the
 * first block of a later phase chains to the previous phase's terminal
 * value through the generic cross-phase state machinery (an incoming
 * column in the consuming phase linked, via a deferred `PendingStateLink`,
 * to a `StateVariable` registered on the producing phase's terminal-stage
 * column — exactly how `block_state` decision variables and reservoir
 * volumes already propagate).
 *
 * The `StateVariable::Key` stores `string_view`s (class name, column name)
 * that must outlive the simulation registry.  Element-registered states
 * use the `constexpr` literals of each `*LP` class; the generic `_prev`
 * link has no such literal — both sides of the link (the consuming-phase
 * resolver and the producing-phase registration hook) build their keys
 * through the interning helpers below, so the views always point into the
 * process-lifetime pool and both keys compare equal.
 */

#pragma once

#include <mutex>
#include <set>
#include <string>
#include <string_view>

#include <gtopt/lp_class_name.hpp>

namespace gtopt
{
namespace detail
{

/// Process-lifetime string pool for cross-phase `_prev` state keys.
/// `StateVariable::Key` (and the per-cell AMPL registry) store
/// `string_view`s; the generic `_prev` link derives its names from parsed
/// user-constraint input, so they are interned here instead of pointing at
/// per-constraint storage.  Deliberately leaked (one small set per
/// process, filled once per run); the mutex makes concurrent interning
/// from parallel cell builds safe.
[[nodiscard]] inline std::string_view intern_prev_link_string(
    std::string_view text)
{
  static auto* const pool = new std::set<std::string, std::less<>> {};
  static std::mutex mtx;
  const std::scoped_lock lock(mtx);
  return std::string_view {*pool->emplace(text).first};
}

}  // namespace detail

/// `class_name` component of a cross-phase `_prev` `StateVariable::Key`
/// for an AMPL element class.  The snake_case class string is interned and
/// wrapped as-is: `full_name()` and `snake_case()` both return it (the
/// snake form is what the per-cell AMPL registry keys on), and the same
/// interned storage is shared by the producing and consuming sides.
[[nodiscard]] inline LPClassName prev_link_key_class_name(
    std::string_view class_name)
{
  return LPClassName {detail::intern_prev_link_string(class_name)};
}

/// `col_name` component of a cross-phase `_prev` `StateVariable::Key`:
/// the `_prev`-stripped base attribute (e.g. `generation`), interned.
[[nodiscard]] inline std::string_view prev_link_key_col_name(
    std::string_view attribute)
{
  return detail::intern_prev_link_string(attribute);
}

/// Attribute name the consuming phase registers the incoming column
/// under: `<base>_in`, mirroring the `value_in` convention of `block_state`
/// decision variables.  Interned — the per-cell AMPL registry stores the
/// attribute as a `string_view`.
[[nodiscard]] inline std::string_view prev_link_incoming_attr(
    std::string_view base_attribute)
{
  std::string name {base_attribute};
  name += "_in";
  return detail::intern_prev_link_string(name);
}

}  // namespace gtopt
