/**
 * @file      element_let.cpp
 * @brief     AMPL `let` statements: change one field of a system element
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <expected>
#include <format>
#include <functional>
#include <map>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/element_let.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/system.hpp>

namespace gtopt
{

namespace
{

/// One changeable field of element type T.
template<typename T>
struct LetField
{
  std::string_view name;
  std::variant<OptReal T::*,
               OptBool T::*,
               OptTRealFieldSched T::*,
               OptTBRealFieldSched T::*>
      member;
};

/// One element class: its AMPL token, its array and its fields.
template<typename T, std::size_t N>
struct LetClass
{
  std::string_view name;
  Array<T> System::* elements;
  std::array<LetField<T>, N> fields;
};

/// Shorthand of the table below: a field name and its member.
template<typename T, typename Member>
[[nodiscard]] constexpr auto let_field(std::string_view name,
                                       Member T::* member) -> LetField<T>
{
  return {
      .name = name,
      .member = member,
  };
}

template<typename T, std::same_as<LetField<T>>... Fields>
[[nodiscard]] constexpr auto let_class(std::string_view name,
                                       Array<T> System::* elements,
                                       Fields... fields)
    -> LetClass<T, sizeof...(Fields)>
{
  return {
      .name = name,
      .elements = elements,
      .fields = {fields...},
  };
}

/// Every class and field `let` can change (docs/user-constraints.md has
/// the same table with the units).
[[nodiscard]] const auto& let_classes()
{
  static const auto kClasses = std::make_tuple(
      let_class("generator",
                &System::generator_array,
                let_field("pmin", &Generator::pmin),
                let_field("pmax", &Generator::pmax),
                let_field("capacity", &Generator::capacity)),
      let_class("commitment",
                &System::commitment_array,
                let_field("pmin", &Commitment::pmin),
                let_field("startup_cost", &Commitment::startup_cost),
                let_field("shutdown_cost", &Commitment::shutdown_cost),
                let_field("ramp_up", &Commitment::ramp_up),
                let_field("ramp_down", &Commitment::ramp_down),
                let_field("startup_ramp", &Commitment::startup_ramp),
                let_field("shutdown_ramp", &Commitment::shutdown_ramp),
                let_field("min_up_time", &Commitment::min_up_time),
                let_field("hot_min_up_time", &Commitment::hot_min_up_time),
                let_field("warm_min_up_time", &Commitment::warm_min_up_time),
                let_field("cold_min_up_time", &Commitment::cold_min_up_time),
                let_field("min_down_time", &Commitment::min_down_time),
                let_field("must_run", &Commitment::must_run)),
      let_class("reserve_provision",
                &System::reserve_provision_array,
                let_field("urmin", &ReserveProvision::urmin),
                let_field("urmax", &ReserveProvision::urmax),
                let_field("drmin", &ReserveProvision::drmin),
                let_field("drmax", &ReserveProvision::drmax),
                let_field("output_min", &ReserveProvision::output_min),
                let_field("output_max", &ReserveProvision::output_max)),
      let_class("reservoir",
                &System::reservoir_array,
                let_field("emin", &Reservoir::emin),
                let_field("emax", &Reservoir::emax),
                let_field("efin", &Reservoir::efin),
                let_field("fmin", &Reservoir::fmin),
                let_field("fmax", &Reservoir::fmax)),
      let_class("waterway",
                &System::waterway_array,
                let_field("fmin", &Waterway::fmin),
                let_field("fmax", &Waterway::fmax)),
      let_class("turbine",
                &System::turbine_array,
                let_field("capacity", &Turbine::capacity)),
      let_class("battery",
                &System::battery_array,
                let_field("emin", &Battery::emin),
                let_field("emax", &Battery::emax),
                let_field("pmax_charge", &Battery::pmax_charge),
                let_field("pmax_discharge", &Battery::pmax_discharge)),
      let_class("line",
                &System::line_array,
                let_field("tmax_ab", &Line::tmax_ab),
                let_field("tmax_ba", &Line::tmax_ba)));
  return kClasses;
}

/// The fields `let` can change in a member of a configuration commitment
/// (`Commitment.members`): the ones the member has of its own.
constexpr auto kMemberFields = std::to_array<LetField<CommitmentMember>>({
    let_field("pmin", &CommitmentMember::pmin),
    let_field("startup_cost", &CommitmentMember::startup_cost),
});

/// Call `f(class)` for the class named @p name; false when there is none.
template<typename F>
[[nodiscard]] bool visit_let_class(std::string_view name, const F& f)
{
  return std::apply(
      [&](const auto&... cls)
      { return ((cls.name == name && (std::invoke(f, cls), true)) || ...); },
      let_classes());
}

template<typename Names>
[[nodiscard]] std::string join_names(const Names& names)
{
  return std::ranges::to<std::string>(
      std::views::join_with(names, std::string_view {", "}));
}

/// The element of @p arr called @p id (`uid:<N>` or a name), or null.
template<typename T>
[[nodiscard]] T* find_element(Array<T>& arr, std::string_view id)
{
  const auto it = std::ranges::find_if(
      arr,
      [&](const T& e)
      { return e.name == id || std::format("uid:{}", e.uid) == id; });
  return it == arr.end() ? nullptr : &*it;
}

/// The member called @p id of a configuration commitment, or null.
[[nodiscard]] CommitmentMember* find_member(System& system, std::string_view id)
{
  for (auto& c : system.commitment_array) {
    const auto it =
        std::ranges::find_if(c.members,
                             [&](const CommitmentMember& m)
                             { return commitment_member_name(c, m) == id; });
    if (it != c.members.end()) {
      return &*it;
    }
  }
  return nullptr;
}

/// The value a field holds now, for the log.
template<typename Field>
[[nodiscard]] std::string describe(const Field& field)
{
  if (!field.has_value()) {
    return "unset";
  }
  if constexpr (requires { std::get_if<Real>(&*field); }) {
    if (const auto* v = std::get_if<Real>(&*field)) {
      return std::format("{}", *v);
    }
    return "a schedule";
  } else {
    return std::format("{}", *field);
  }
}

/// Set one field (the value of a flag was checked before).
template<typename T>
void set_field(T& element, const LetField<T>& f, const ElementLet& let)
{
  std::visit(
      [&](const auto member)
      {
        auto& field = element.*member;
        const auto before = describe(field);
        if constexpr (std::same_as<std::remove_cvref_t<decltype(field)>,
                                   OptBool>) {
          field = let.value == 1.0;
        } else {
          field = let.value;
        }
        SPDLOG_INFO("{}: let {}('{}').{}: {} -> {}",
                    let.origin,
                    let.element_class,
                    let.id,
                    let.field,
                    before,
                    let.value);
      },
      f.member);
}

}  // namespace

std::expected<void, std::string> check_element_let_field(
    std::string_view element_class, std::string_view field)
{
  std::expected<void, std::string> result {};
  const bool known = visit_let_class(
      element_class,
      [&](const auto& cls)
      {
        const auto names = cls.fields
            | std::views::transform([](const auto& f) { return f.name; });
        if (!std::ranges::contains(names, field)) {
          result = std::unexpected(
              std::format("`let` cannot change '{}' of a {} (it can change: "
                          "{})",
                          field,
                          element_class,
                          join_names(names)));
        }
      });
  if (!known) {
    const auto names =
        std::apply([](const auto&... cls)
                   { return std::vector<std::string_view> {cls.name...}; },
                   let_classes());
    return std::unexpected(
        std::format("`let` cannot change a '{}' (it can change: {})",
                    element_class,
                    join_names(names)));
  }
  return result;
}

std::expected<void, std::string> apply_element_lets(
    System& system, std::span<const ElementLet> lets)
{
  // Everything is checked before the first change.  `target` is the uid
  // of the element (the name of a configuration member), so `'G1'` and
  // `'uid:1'` are seen as the same one.
  std::map<std::tuple<std::string_view, std::string, std::string_view>,
           const ElementLet*>
      seen;
  std::vector<const ElementLet*> to_apply;
  for (const auto& let : lets) {
    if (auto ok = check_element_let_field(let.element_class, let.field); !ok) {
      return std::unexpected(std::format("{}: {}", let.origin, ok.error()));
    }
    std::string target;
    (void)visit_let_class(
        let.element_class,
        [&](const auto& cls)
        {
          if (const auto* e = find_element(system.*cls.elements, let.id)) {
            target = std::format("uid:{}", e->uid);
          }
        });
    if (target.empty() && let.element_class == "commitment"
        && find_member(system, let.id) != nullptr)
    {
      if (!std::ranges::contains(
              kMemberFields, let.field, &LetField<CommitmentMember>::name))
      {
        return std::unexpected(std::format(
            "{}: `let` cannot change '{}' of '{}', a member of a "
            "configuration commitment (it can change: {}); change the "
            "configuration",
            let.origin,
            let.field,
            let.id,
            join_names(
                kMemberFields
                | std::views::transform(&LetField<CommitmentMember>::name))));
      }
      target = let.id;
    }
    if (target.empty()) {
      return std::unexpected(std::format("{}: let: there is no {} '{}'",
                                         let.origin,
                                         let.element_class,
                                         let.id));
    }
    const auto [it, fresh] = seen.try_emplace(
        std::tuple {
            std::string_view {let.element_class},
            std::move(target),
            std::string_view {let.field},
        },
        &let);
    if (fresh) {
      to_apply.push_back(&let);
    } else if (it->second->value != let.value) {
      return std::unexpected(
          std::format("{}: let {}('{}').{} := {} contradicts {} (value {})",
                      let.origin,
                      let.element_class,
                      let.id,
                      let.field,
                      let.value,
                      it->second->origin,
                      it->second->value));
    }
    if (let.field == "must_run" && let.value != 0.0 && let.value != 1.0) {
      return std::unexpected(
          std::format("{}: let {}('{}').must_run: the value is 0 or 1, got {}",
                      let.origin,
                      let.element_class,
                      let.id,
                      let.value));
    }
  }

  const auto apply =
      [](auto* element, const auto& fields, const ElementLet& let)
  {
    const auto f = std::ranges::find_if(
        fields, [&](const auto& field) { return field.name == let.field; });
    if (element == nullptr || f == std::ranges::end(fields)) {
      return false;
    }
    set_field(*element, *f, let);
    return true;
  };
  for (const auto* let : to_apply) {
    bool done = false;
    (void)visit_let_class(
        let->element_class,
        [&](const auto& cls)
        {
          done = apply(
              find_element(system.*cls.elements, let->id), cls.fields, *let);
        });
    if (!done && let->element_class == "commitment") {
      (void)apply(find_member(system, let->id), kMemberFields, *let);
    }
  }
  return {};
}

}  // namespace gtopt
