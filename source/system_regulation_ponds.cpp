/**
 * @file      system_regulation_ponds.cpp
 * @brief     System::expand_regulation_ponds — regulation ponds of the
 *            hydro plants as cyclic storages (ReservoirLP / StorageLP)
 * @date      2026-12-08
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <expected>
#include <format>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

#include <gtopt/builtin_defaults.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/system.hpp>

namespace gtopt
{

namespace
{

/// Uid of a junction referenced by uid or name (nullopt: unknown).
[[nodiscard]] std::optional<Uid> pond_junction_uid(const Array<Junction>& arr,
                                                   const SingleId& id)
{
  for (const auto& j : arr) {
    if (const auto* u = std::get_if<Uid>(&id); u != nullptr && *u == j.uid) {
      return j.uid;
    }
    if (const auto* n = std::get_if<Name>(&id); n != nullptr && *n == j.name) {
      return j.uid;
    }
  }
  return std::nullopt;
}

/// Scalar value of a field schedule (nullopt: vector / file / unset).
[[nodiscard]] std::optional<Real> pond_scalar(const OptTRealFieldSched& f)
{
  if (!f.has_value()) {
    return std::nullopt;
  }
  if (const auto* r = std::get_if<Real>(&*f); r != nullptr) {
    return *r;
  }
  return std::nullopt;
}

/// Intake junction of a turbine: `junction_a` (built-in mode) or the
/// `junction_a` of its waterway.  Nullopt for flow-driven turbines.
[[nodiscard]] OptSingleId pond_intake(const Turbine& tur,
                                      const Array<Waterway>& waterways)
{
  if (tur.junction_a.has_value()) {
    return tur.junction_a;
  }
  if (!tur.waterway.has_value()) {
    return std::nullopt;
  }
  for (const auto& w : waterways) {
    const auto& id = *tur.waterway;
    const auto* u = std::get_if<Uid>(&id);
    const auto* n = std::get_if<Name>(&id);
    if ((u != nullptr && *u == w.uid) || (n != nullptr && *n == w.name)) {
      return w.junction_a;
    }
  }
  return std::nullopt;
}

/// Scalar of a (stage, block) schedule (nullopt: vector / file / unset).
[[nodiscard]] std::optional<Real> pond_scalar_tb(const OptTBRealFieldSched& f)
{
  if (!f.has_value()) {
    return std::nullopt;
  }
  if (const auto* r = std::get_if<Real>(&*f); r != nullptr) {
    return *r;
  }
  return std::nullopt;
}

/// Turbine flow capacity Qmax [m³/s] bounding the pond exchange column:
/// `Turbine.capacity`, else the generator's scalar pmax / capacity [MW]
/// over the conversion rate efficiency × production_factor [MW/(m³/s)].
/// Nullopt when neither is a positive scalar.
[[nodiscard]] std::optional<Real> pond_qmax(const Turbine& tur,
                                            const Array<Generator>& gens)
{
  if (const auto q = pond_scalar(tur.capacity); q && *q > 0.0) {
    return q;
  }
  const auto pf = pond_scalar(tur.production_factor);
  const auto eff = pond_scalar(tur.efficiency).value_or(1.0);
  if (!pf || *pf * eff <= 0.0) {
    return std::nullopt;
  }
  for (const auto& g : gens) {
    const auto* u = std::get_if<Uid>(&tur.generator);
    const auto* n = std::get_if<Name>(&tur.generator);
    if ((u == nullptr || *u != g.uid) && (n == nullptr || *n != g.name)) {
      continue;
    }
    auto pmax = pond_scalar_tb(g.pmax);
    if (!pmax) {
      pmax = pond_scalar(g.capacity);
    }
    if (pmax && *pmax > 0.0) {
      return *pmax / (*pf * eff);
    }
    return std::nullopt;
  }
  return std::nullopt;
}

}  // namespace

std::optional<Real> regulation_pond_own_energy(const Turbine& tur,
                                               Real volume) noexcept
{
  const auto pf = pond_scalar(tur.production_factor);
  if (!pf) {
    return tur.regulation_energy;
  }
  const auto eff = pond_scalar(tur.efficiency).value_or(1.0);
  return volume * eff * *pf / 0.0036;
}

std::expected<OptReal, std::string> regulation_pond_volume(const Turbine& tur)
{
  constexpr double hm3_per_m3s_h = 0.0036;
  constexpr double rtol = 1e-6;
  const auto& volume = tur.regulation_volume;
  const auto& hours = tur.regulation_hours;
  if (!hours) {
    return volume;
  }
  if (*hours < 0.0) {
    return std::unexpected(std::format(
        "Turbine '{}': regulation_hours {} h < 0", tur.name, *hours));
  }
  const auto qmax = pond_scalar(tur.capacity);
  if (!qmax) {
    if (volume) {
      return volume;  // nothing to check against; the volume is the data
    }
    return std::unexpected(
        std::format("Turbine '{}': regulation_hours = {} h needs a scalar "
                    "flow capacity (m³/s) to derive the pond volume; give "
                    "regulation_volume instead",
                    tur.name,
                    *hours));
  }
  const double from_hours = *hours * *qmax * hm3_per_m3s_h;
  if (!volume) {
    return from_hours;
  }
  if (std::abs(*volume - from_hours)
      > rtol * std::max(std::abs(*volume), std::abs(from_hours)))
  {
    return std::unexpected(std::format(
        "Turbine '{}': regulation_volume = {} hm³ and regulation_hours = {} h "
        "(× capacity {} m³/s × 0.0036 = {} hm³) disagree; give one of them",
        tur.name,
        *volume,
        *hours,
        *qmax,
        from_hours));
  }
  return volume;
}

void System::expand_regulation_ponds(const PlanningOptionsLP& options)
{
  const auto mode = options.model_options().regulation_ponds.value_or(
      PlanningOptionsLP::default_regulation_ponds);
  if (mode != "off" && mode != "cyclic") {
    throw std::invalid_argument(std::format(
        "model_options.regulation_ponds: unknown value '{}' (off / cyclic)",
        mode));
  }
  if (mode != "cyclic") {
    return;
  }
  const double min_mwh = options.regulation_pond_min_mwh();

  std::set<Uid> storage_junctions;
  for (const auto& r : reservoir_array) {
    if (const auto j = pond_junction_uid(junction_array, r.junction)) {
      storage_junctions.insert(*j);
    }
  }
  Uid next = 1;
  for (const auto& r : reservoir_array) {
    next = std::max(next, Uid {r.uid + 1});
  }
  std::set<std::string> names;
  for (const auto& r : reservoir_array) {
    names.insert(r.name);
  }

  int n_ponds = 0;
  double total_mwh = 0.0;
  std::vector<std::string> lost;  ///< ponds that cannot be built
  for (const auto& tur : turbine_array) {
    const auto resolved = regulation_pond_volume(tur);
    if (!resolved) {
      throw std::invalid_argument(resolved.error());
    }
    const auto volume = resolved->value_or(0.0);
    if (volume <= 0.0) {
      continue;
    }
    if (const auto qmax = pond_scalar(tur.capacity);
        qmax && *qmax > 0.0 && !tur.regulation_hours)
    {
      SPDLOG_DEBUG(
          "Turbine '{}': regulation pond {} hm³ = {:.3g} h at "
          "capacity {} m³/s",
          tur.name,
          volume,
          volume / (*qmax * 0.0036),
          *qmax);
    }
    const auto vmin = tur.regulation_vmin.value_or(0.0);
    if (vmin < 0.0 || vmin >= volume) {
      throw std::invalid_argument(
          std::format("Turbine '{}': regulation_vmin {} hm3 outside [0, "
                      "regulation_volume = {} hm3)",
                      tur.name,
                      vmin,
                      volume));
    }
    const auto cycle = tur.regulation_cycle.value_or("daily");
    if (cycle != "daily" && cycle != "weekly" && cycle != "stage") {
      throw std::invalid_argument(
          std::format("Turbine '{}': unknown regulation_cycle '{}' "
                      "(daily / weekly / stage)",
                      tur.name,
                      cycle));
    }

    // Threshold energy = the plant's OWN pond energy [MWh]:
    // V [hm³] · efficiency · production_factor [MW/(m³/s)] / 0.0036.
    // `regulation_energy` is only the fallback for a non-scalar
    // production_factor (never a cascade energy).
    const auto energy = regulation_pond_own_energy(tur, volume);
    if (!energy) {
      lost.push_back(std::format(
          "{} ({} hm³, energy unknown: non-scalar production_factor and no "
          "regulation_energy)",
          tur.name,
          volume));
      continue;
    }
    if (tur.regulation_energy && pond_scalar(tur.production_factor)
        && std::abs(*tur.regulation_energy - *energy)
            > 1e-3 * std::max(*energy, 1.0))
    {
      SPDLOG_WARN(
          "Turbine '{}': regulation_energy {} MWh differs from the own pond "
          "energy V·η·pf/0.0036 = {:.4g} MWh (a cascade energy?); the own "
          "energy is used",
          tur.name,
          *tur.regulation_energy,
          *energy);
    }
    if (*energy < min_mwh) {
      SPDLOG_INFO(
          "Turbine '{}': regulation pond {:.3g} MWh < regulation_pond_min_mwh "
          "{} MWh, kept run-of-river",
          tur.name,
          *energy,
          min_mwh);
      continue;
    }

    const auto intake = pond_intake(tur, waterway_array);
    const auto j_uid = intake ? pond_junction_uid(junction_array, *intake)
                              : std::optional<Uid> {};
    if (!j_uid) {
      lost.push_back(
          std::format("{} ({:.4g} MWh, no intake junction: a flow-driven "
                      "run-of-river plant)",
                      tur.name,
                      *energy));
      continue;
    }
    const auto qmax = pond_qmax(tur, generator_array);
    if (!qmax) {
      lost.push_back(std::format(
          "{} ({:.4g} MWh, no flow capacity to bound the pond exchange: "
          "set Turbine.capacity [m³/s] or a scalar generator pmax and "
          "production_factor)",
          tur.name,
          *energy));
      continue;
    }
    if (storage_junctions.contains(*j_uid)) {
      // Never two storages for one pond: the existing Reservoir (a
      // --ror-as-reservoirs promotion or a real reservoir) wins.
      SPDLOG_WARN(
          "Turbine '{}': regulation pond NOT applied, its intake junction "
          "already holds a Reservoir (e.g. a --ror-as-reservoirs "
          "promotion); the existing storage is kept",
          tur.name);
      continue;
    }

    auto name = tur.name + "_pond";
    while (names.contains(name)) {
      name += '_';
    }
    names.insert(name);
    storage_junctions.insert(*j_uid);

    Reservoir pond {
        .uid = next++,
        .name = name,
        .junction = SingleId {*j_uid},
        .capacity = volume,
        .emin = vmin,
        .emax = volume,
    };
    // The exchange column (net flow junction ↔ pond, signed) is bounded
    // by the turbine flow capacity: no free column, no fictitious water
    // path.  No spill path of its own: excess water stays in the intake
    // junction (its drain / downstream waterways).
    pond.fmin = -*qmax;
    pond.fmax = qmax;
    pond.spillway_capacity = 0.0;
    // Cyclic storage, never a state (state belongs to the real
    // reservoirs): `daily` closes every day (daily_cycle stage close +
    // 24 h windows inside longer chronological stages), `weekly` every
    // 168 h, `stage` at each stage end.
    pond.use_state_variable = false;
    // The pond is added after validation (`fill_energy_equivalent_factors`
    // never sees it): give it the plant's own factor [MWh/hm³] so it is
    // not left at the unvalidated fallback of 1.
    if (const auto pf = pond_scalar(tur.production_factor)) {
      pond.energy_equivalent_factor =
          pond_scalar(tur.efficiency).value_or(1.0) * *pf / 0.0036;
    }
    if (cycle == "daily") {
      pond.daily_cycle = true;
      pond.cycle_window = 24.0;
    } else if (cycle == "weekly") {
      pond.cycle_window = 168.0;
    } else if (options.model_options().reservoir_spill_profile.value_or(
                   DefaultRef<std::string> {"model", "reservoir-spill-profile"})
               == "auto")
    {
      // `stage`: no window, but the pond still orders the blocks in time,
      // so its junction spills by block like the daily and weekly ponds.
      pond.spill_profile = "free";
    }
    reservoir_array.push_back(std::move(pond));
    ++n_ponds;
    total_mwh += *energy;
  }
  if (!lost.empty()) {
    std::string list;
    for (const auto& l : lost) {
      list += std::format("\n  - {}", l);
    }
    throw std::invalid_argument(std::format(
        "model_options.regulation_ponds = cyclic: {} pond(s) at or above "
        "regulation_pond_min_mwh = {} MWh cannot be built (never skipped "
        "silently; give the plant an intake junction, e.g. plp2gtopt "
        "--regulation-ponds cyclic, or drop its regulation data):{}",
        lost.size(),
        min_mwh,
        list));
  }
  if (n_ponds > 0) {
    SPDLOG_INFO(
        "regulation_ponds = cyclic: {} pond(s) as cyclic storages, {:.1f} MWh",
        n_ponds,
        total_mwh);
  }
}

}  // namespace gtopt
