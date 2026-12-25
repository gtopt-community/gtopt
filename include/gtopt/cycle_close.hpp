/**
 * @file      cycle_close.hpp
 * @brief     Per-stage form of the storage cycle close
 * @date      2026-11-30
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A storage without a state variable (a `daily_cycle` battery, or
 * `use_state_variable = false`) closes every stage with the
 * `storage_close` row.  `cycle_close` selects its form per stage:
 *
 * - `equal` — DEFAULT.  `efin == eini` (the historical close).
 * - `le`    — `efin <= eini`: the stored energy may only decay or be
 *             discharged over the stage.  The relaxation a battery that
 *             cannot charge in a stage needs when it starts with energy
 *             and has a standing loss (`equal` is infeasible there).
 * - `none`  — no close row: the level carries on, and the next close of
 *             the same phase returns to the start of the run of `none`
 *             stages (`none … none equal` = one cycle over the run).
 *
 * The JSON field is a single name (every stage) or an array of names,
 * one per active stage in simulation order (an empty string, or a
 * missing trailing entry, keeps the default for that stage).
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <variant>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/enum_option.hpp>

namespace gtopt
{

enum class CycleClose : uint8_t
{
  equal = 0,  ///< efin == eini (default).
  le = 1,  ///< efin <= eini.
  none = 2,  ///< No close row.
};

inline constexpr auto cycle_close_entries =
    std::to_array<EnumEntry<CycleClose>>({
        {.name = "equal", .value = CycleClose::equal},
        {.name = "le", .value = CycleClose::le},
        {.name = "none", .value = CycleClose::none},
    });

[[nodiscard]] constexpr auto enum_entries(CycleClose /*tag*/) noexcept
{
  return std::span {cycle_close_entries};
}

/// `cycle_close` field: one name for every stage, or one per active stage.
using CycleCloseSched = std::variant<Name, std::vector<Name>>;
using OptCycleCloseSched = std::optional<CycleCloseSched>;

/// Name given for the active stage at position @p stage_index; empty when
/// the field is unset, the array is shorter or the entry is empty.
[[nodiscard]] inline std::string_view cycle_close_name_at(
    const OptCycleCloseSched& sched, std::size_t stage_index) noexcept
{
  if (!sched) {
    return {};
  }
  if (const auto* one = std::get_if<Name>(&*sched)) {
    return *one;
  }
  const auto& per_stage = std::get<std::vector<Name>>(*sched);
  return stage_index < per_stage.size()
      ? std::string_view {per_stage[stage_index]}
      : std::string_view {};
}

/// Explicit close form of the active stage at position @p stage_index:
/// `nullopt` when unset there (the default `equal` applies, or the
/// `auto_relax_unchargeable_close` rule), or when the name is not valid
/// (`validate_planning` reports it).
[[nodiscard]] inline std::optional<CycleClose> cycle_close_at(
    const OptCycleCloseSched& sched, std::size_t stage_index) noexcept
{
  const auto name = cycle_close_name_at(sched, stage_index);
  if (name.empty()) {
    return std::nullopt;
  }
  return enum_from_name<CycleClose>(name);
}

/// First name of @p sched that is not a valid `CycleClose` (empty when
/// all are valid).  Empty entries of an array are valid (default).
[[nodiscard]] inline std::string_view first_invalid_cycle_close(
    const OptCycleCloseSched& sched) noexcept
{
  if (!sched) {
    return {};
  }
  const auto bad = [](std::string_view n)
  { return !n.empty() && !enum_from_name<CycleClose>(n).has_value(); };
  if (const auto* one = std::get_if<Name>(&*sched)) {
    if (one->empty() || bad(*one)) {
      return one->empty() ? std::string_view {"\"\""} : std::string_view {*one};
    }
    return {};
  }
  for (const auto& n : std::get<std::vector<Name>>(*sched)) {
    if (bad(n)) {
      return n;
    }
  }
  return {};
}

}  // namespace gtopt
