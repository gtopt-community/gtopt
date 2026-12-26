/**
 * @file      system_ac_reserve.cpp
 * @brief     System::expand_ac_reserve — calibration zones and battery
 *            provisions of the reactive / fault-level reserve
 * @date      2026-11-28
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <optional>
#include <set>
#include <string>
#include <variant>

#include <gtopt/builtin_defaults.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/system.hpp>

namespace gtopt
{

namespace
{

template<typename T>
[[nodiscard]] Uid next_free_uid(const Array<T>& arr)
{
  Uid u = 1;
  for (const auto& e : arr) {
    u = std::max(u, Uid {e.uid + 1});
  }
  return u;
}

/// Uid of an element referenced by uid or name (nullopt: unknown).
template<typename T>
[[nodiscard]] std::optional<Uid> uid_of(const Array<T>& arr, const SingleId& id)
{
  for (const auto& e : arr) {
    if (const auto* u = std::get_if<Uid>(&id)) {
      if (e.uid == *u) {
        return e.uid;
      }
    } else if (e.name == std::get<Name>(id)) {
      return e.uid;
    }
  }
  return std::nullopt;
}

template<typename T>
[[nodiscard]] const T* find_elem(const Array<T>& arr, const SingleId& id)
{
  const auto u = uid_of(arr, id);
  if (!u) {
    return nullptr;
  }
  const auto it = std::ranges::find(arr, *u, &T::uid);
  return it == arr.end() ? nullptr : &*it;
}

}  // namespace

void System::expand_ac_reserve(const PlanningOptionsLP& options)
{
  // battery provisions: the battery's discharge generator
  for (auto& rp : reserve_provision_array) {
    if (!rp.battery || rp.generator) {
      continue;
    }
    const auto* bat = find_elem(battery_array, *rp.battery);
    if (bat == nullptr) {
      continue;  // validate_planning reports the dangling reference
    }
    const auto gen_name = bat->name + "_gen";
    if (std::ranges::contains(generator_array, gen_name, &Generator::name)) {
      rp.generator = SingleId {gen_name};
      continue;
    }
    for (const auto& cv : converter_array) {
      if (uid_of(battery_array, cv.battery) == bat->uid) {
        rp.generator = cv.generator;
        break;
      }
    }
  }

  const auto& mo = options.model_options();
  const auto mode =
      mo.ac_check.value_or(DefaultRef<std::string> {"model", "ac-check"});
  const auto calibrate = mo.ac_check_calibrate.value_or(
      DefaultRef<std::string> {"model", "ac-check-calibrate"});
  if (mode == "off" || (calibrate != "voltage" && calibrate != "both")) {
    return;
  }
  if (std::ranges::any_of(reserve_zone_array,
                          [](const auto& rz)
                          { return rz.has_reactive_requirement(); }))
  {
    return;  // explicit reactive zones win
  }
  const auto zones = mo.ac_check_calibrate_zones.value_or(
      DefaultRef<std::string> {"model", "ac-check-calibrate-zones"});
  if (zones == "explicit") {
    return;
  }
  const bool use_reserve = zones == "reserve" && !reserve_zone_array.empty();
  // a calibrated requirement must stay feasible: priced at the global
  // reserve shortage cost, else at the system VOLL (the demand fail cost,
  // else the largest per-demand fcost), else 1000 USD/MWh
  const auto cost = options.reserve_shortage_cost().value_or(
      options.system_voll() > 0.0
          ? options.system_voll()
          : PlanningOptionsLP::default_demand_fail_cost.value());
  auto prov_uid = next_free_uid(reserve_provision_array);

  if (use_reserve) {
    // bus set of every zone: `buses`, else its provisions' generators
    std::vector<std::set<Uid>> zone_buses(reserve_zone_array.size());
    for (std::size_t z = 0; z < reserve_zone_array.size(); ++z) {
      auto& rz = reserve_zone_array[z];
      rz.reactive_req = OptTBRealFieldSched {0.0};
      if (!rz.reactive_cost) {
        rz.reactive_cost = OptTBRealFieldSched {cost};
      }
      rz.auto_calibrate = true;
      for (const auto& b : rz.buses) {
        if (const auto u = uid_of(bus_array, b)) {
          zone_buses[z].insert(*u);
        }
      }
      if (!rz.buses.empty()) {
        continue;
      }
      for (const auto& rp : reserve_provision_array) {
        const bool member = std::ranges::any_of(
            rp.reserve_zones,
            [&](const SingleId& id)
            { return uid_of(reserve_zone_array, id) == rz.uid; });
        if (!member || !rp.generator) {
          continue;
        }
        if (const auto* g = find_elem(generator_array, *rp.generator)) {
          if (const auto u = uid_of(bus_array, g->bus)) {
            zone_buses[z].insert(*u);
          }
        }
      }
    }
    // capacitor banks without a provision: the zones holding their bus
    // (every zone when none does)
    for (const auto& cap : capacitor_array) {
      const bool provided = std::ranges::any_of(
          reserve_provision_array,
          [&](const auto& rp)
          {
            return rp.capacitor
                && uid_of(capacitor_array, *rp.capacitor) == cap.uid;
          });
      if (provided) {
        continue;
      }
      const auto bu = uid_of(bus_array, cap.bus);
      Array<SingleId> zs;
      for (std::size_t z = 0; z < reserve_zone_array.size(); ++z) {
        if (bu && zone_buses[z].contains(*bu)) {
          zs.emplace_back(reserve_zone_array[z].uid);
        }
      }
      if (zs.empty()) {
        for (const auto& rz : reserve_zone_array) {
          zs.emplace_back(Uid {rz.uid});
        }
      }
      reserve_provision_array.push_back(ReserveProvision {
          .uid = prov_uid++,
          .name = cap.name + "_acq",
          .capacitor = SingleId {Uid {cap.uid}},
          .reserve_zones = std::move(zs),
      });
    }
    SPDLOG_INFO(
        "AC check calibration: reactive requirement on the {} reserve "
        "zone(s) of the case",
        reserve_zone_array.size());
    return;
  }

  // one system-wide zone
  const auto zuid = next_free_uid(reserve_zone_array);
  const std::string zname = "ac_system";
  reserve_zone_array.push_back(ReserveZone {
      .uid = zuid,
      .name = zname,
      .reactive_req = OptTBRealFieldSched {0.0},
      .reactive_cost = OptTBRealFieldSched {cost},
      .auto_calibrate = true,
  });
  int n = 0;
  for (const auto& g : generator_array) {
    if (!g.vset && !g.qmax && !g.smax) {
      continue;  // no reactive data: not a reactive source
    }
    reserve_provision_array.push_back(ReserveProvision {
        .uid = prov_uid++,
        .name = g.name + "_acq",
        .generator = SingleId {Uid {g.uid}},
        .reserve_zones = {SingleId {Uid {zuid}}},
    });
    ++n;
  }
  for (const auto& cap : capacitor_array) {
    reserve_provision_array.push_back(ReserveProvision {
        .uid = prov_uid++,
        .name = cap.name + "_acq",
        .capacitor = SingleId {Uid {cap.uid}},
        .reserve_zones = {SingleId {Uid {zuid}}},
    });
    ++n;
  }
  SPDLOG_INFO(
      "AC check calibration: one system-wide reactive zone '{}' with {} "
      "provision(s)",
      zname,
      n);
}

}  // namespace gtopt
