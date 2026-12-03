/**
 * @file      planning_lp_storage_scale.cpp
 * @brief     Automatic energy scaling of storage elements
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One rule for every StorageLP-based element: the LP energy column gets a
 * power-of-ten scale (`physical = LP × scale`) derived from the storage
 * size, so a 0.5 MWh battery and a 10 TWh reservoir chain share an LP
 * with comparable column magnitudes.
 *
 *   E > 1000 : s = 10^ceil(log10(E / 1000))     LP energy in (100, 1000]
 *   1 ≤ E ≤ 1000 : s = 1                        LP energy = physical
 *   E < 1    : s = 10^floor(log10(E))           LP energy in [1, 10)
 *              (symmetric rule only), s clamped to [1e-3, 1e6]
 *
 * Reservoirs and LNG terminals use the upper branch only (the historical
 * rule, results unchanged); batteries and the other storages use the
 * symmetric one, behind `model_options.auto_scale_batteries` /
 * `auto_scale_storage`.  An explicit `variable_scales` energy entry (per
 * element or class-wide) always wins, and `auto_scale = false`
 * (`--no-scale`) disables every rule.  Scales enter the LP through
 * `VariableScaleMap`: bounds, costs, duals, outputs and SDDP cut
 * coefficients are converted with the column scale, so only the LP
 * conditioning changes.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <optional>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

#include <gtopt/allowance_pool.hpp>
#include <gtopt/ammonia_storage.hpp>
#include <gtopt/battery.hpp>
#include <gtopt/hydrogen_storage.hpp>
#include <gtopt/lng_terminal.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/reservoir.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/thermal_storage.hpp>
#include <gtopt/variable_scale.hpp>
#include <spdlog/spdlog.h>

namespace gtopt
{

namespace
{

constexpr std::string_view energy_variable = "energy";

/// Largest value of a scalar / per-stage / per-(stage, block) field
/// schedule; nullopt when unset or file-backed (not resolvable before
/// the LP is built).
template<typename OptFS>
[[nodiscard]] std::optional<double> max_of(const OptFS& fs)
{
  if (!fs.has_value()) {
    return std::nullopt;
  }
  if (std::holds_alternative<double>(*fs)) {
    return std::get<double>(*fs);
  }
  if constexpr (std::is_same_v<OptFS, OptTRealFieldSched>) {
    if (std::holds_alternative<std::vector<Real>>(*fs)) {
      const auto& vec = std::get<std::vector<Real>>(*fs);
      if (!vec.empty()) {
        return *std::ranges::max_element(vec);
      }
    }
  } else if constexpr (std::is_same_v<OptFS, OptTBRealFieldSched>) {
    using Mat = std::vector<std::vector<Real>>;
    if (std::holds_alternative<Mat>(*fs)) {
      std::optional<double> mx;
      for (const auto& row : std::get<Mat>(*fs)) {
        for (const auto v : row) {
          mx = mx ? std::max(*mx, v) : v;
        }
      }
      return mx;
    }
  }
  return std::nullopt;  // FileSched
}

/// First positive candidate (emax, else capacity, else capmax).
[[nodiscard]] std::optional<double> first_positive(
    std::initializer_list<std::optional<double>> candidates)
{
  for (const auto& c : candidates) {
    if (c.has_value() && *c > 0.0) {
      return c;
    }
  }
  return std::nullopt;
}

/// True when `variable_scales` already holds an energy entry for this
/// element: per element (class + uid) or class-wide (class, no uid).
[[nodiscard]] bool has_explicit_energy_scale(const Array<VariableScale>& scales,
                                             std::string_view class_name,
                                             Uid uid)
{
  return std::ranges::any_of(scales,
                             [&](const VariableScale& vs)
                             {
                               return vs.class_name == class_name
                                   && vs.variable == energy_variable
                                   && (vs.uid == uid || vs.uid == unknown_uid);
                             });
}

/// Append an auto energy scale for every element of @p elements whose
/// size (from @p magnitude_of) yields a scale other than 1.  Returns the
/// number of entries added.
template<typename Elements, typename MagnitudeFn>
std::size_t add_energy_scales(Array<VariableScale>& scales,
                              const Elements& elements,
                              std::string_view class_name,
                              const MagnitudeFn& magnitude_of,
                              double solver_infinity,
                              PlanningLP::StorageScaleBand band)
{
  std::size_t count = 0;
  for (const auto& el : elements) {
    if (has_explicit_energy_scale(scales, class_name, el.uid)) {
      continue;
    }
    const std::optional<double> magnitude = magnitude_of(el);
    if (!magnitude.has_value()) {
      continue;
    }
    const double scale =
        PlanningLP::storage_energy_scale(*magnitude, solver_infinity, band);
    if (scale == 1.0) {
      continue;
    }
    scales.push_back(VariableScale {
        .class_name {class_name},
        .variable {energy_variable},
        .uid = el.uid,
        .scale = scale,
        .name {el.name},
    });
    ++count;
  }
  return count;
}

[[nodiscard]] bool auto_scale_enabled(const PlanningOptions& opts)
{
  // Global `auto_scale = false` kill switch (`--no-scale`): skip every
  // auto-scale heuristic so LP coefficients stay in raw physical units.
  return opts.model_options.auto_scale.value_or(
      PlanningOptionsLP::default_auto_scale);
}

}  // namespace

double PlanningLP::storage_energy_scale(double magnitude,
                                        double solver_infinity,
                                        StorageScaleBand band) noexcept
{
  // `is_infinity` rejects sentinel "no-bound" sizes (e.g. emax = 1e30):
  // folding them into col_scale propagates 1e30-size multipliers into
  // LP coefficients and Benders cuts.  The threshold is the active
  // solver's `infinity()` (CPLEX 1e20, HiGHS / OSI / Gurobi 1e30).
  if (!std::isfinite(magnitude) || magnitude <= 0.0
      || is_infinity(magnitude, solver_infinity))
  {
    return 1.0;
  }

  if (magnitude > storage_scale_band_hi) {
    // Round UP to the next decade: LP = E / s in (100, 1000].  The /1000
    // divisor keeps Benders cut state coefficients
    // `rc * energy_scale / scale_obj` O(1e-2)..O(1) for reservoir water
    // values; without it 10^ceil(log10(1453)) = 10^4 drove cut rows to
    // κ ~ 10^10 once the cut pool accumulated.
    const double s = std::pow(
        10.0, std::ceil(std::log10(magnitude / storage_scale_band_hi)));
    return band == StorageScaleBand::symmetric ? std::min(s, storage_scale_max)
                                               : s;
  }

  if (band == StorageScaleBand::symmetric && magnitude < storage_scale_band_lo)
  {
    // Round DOWN to the decade: LP = E / s in [1, 10).
    const double s = std::pow(
        10.0, std::floor(std::log10(magnitude / storage_scale_band_lo)));
    return std::max(s, storage_scale_min);
  }

  return 1.0;
}

// ── Reservoirs (upper branch only, historical rule) ─────────────────────

void PlanningLP::auto_scale_reservoirs(Planning& planning,
                                       double solver_infinity)
{
  auto& opts = planning.options;
  if (!auto_scale_enabled(opts)) {
    return;
  }

  // ENERGY-ONLY auto-scaling.  Flow scales were intentionally REMOVED
  // 2026-04-30: `Reservoir.fmax` is typically a sentinel "no bound"
  // value (1e30) rather than a real physical magnitude, so deriving
  // `flow_scale` from fmax produced absurd `col_scale = 1e30` entries
  // that broke Benders cut numerics (a past regression).
  // Users who want a non-unit flow scale declare it explicitly via
  // `PlanningOptions::variable_scales`.
  const auto count = add_energy_scales(
      opts.variable_scales,
      planning.system.reservoir_array,
      Reservoir::class_name.full_name(),
      [](const Reservoir& rsv) { return max_of(rsv.emax); },
      solver_infinity,
      StorageScaleBand::upper_only);

  if (count > 0) {
    spdlog::info(
        "  Auto scale_reservoir: {} energy per-element scale(s) computed",
        count);
  }
}

// ── LNG terminals (upper branch only, historical rule) ──────────────────

void PlanningLP::auto_scale_lng_terminals(Planning& planning,
                                          double solver_infinity)
{
  auto& opts = planning.options;
  if (!auto_scale_enabled(opts)) {
    return;
  }

  const auto count = add_energy_scales(
      opts.variable_scales,
      planning.system.lng_terminal_array,
      LngTerminal::class_name.full_name(),
      [](const LngTerminal& lng) { return max_of(lng.emax); },
      solver_infinity,
      StorageScaleBand::upper_only);

  if (count > 0) {
    spdlog::info(
        "  Auto scale_lng_terminal: computed energy scales for {} LNG "
        "terminals",
        count);
  }
}

// ── Batteries and the other storages (symmetric rule) ───────────────────

void PlanningLP::auto_scale_storage(Planning& planning, double solver_infinity)
{
  auto& opts = planning.options;
  if (!auto_scale_enabled(opts)) {
    return;
  }
  const auto& mo = opts.model_options;
  const auto& sys = planning.system;
  auto& scales = opts.variable_scales;
  constexpr auto band = StorageScaleBand::symmetric;

  // emax, else installed capacity, else the expansion ceiling.
  const auto size_of = [](const auto& el)
  {
    return first_positive({
        max_of(el.emax),
        max_of(el.capacity),
        max_of(el.capmax),
    });
  };

  std::size_t battery_count = 0;
  if (mo.auto_scale_batteries.value_or(
          PlanningOptionsLP::default_auto_scale_batteries))
  {
    battery_count = add_energy_scales(scales,
                                      sys.battery_array,
                                      Battery::class_name.full_name(),
                                      size_of,
                                      solver_infinity,
                                      band);
  }

  std::size_t storage_count = 0;
  if (mo.auto_scale_storage.value_or(
          PlanningOptionsLP::default_auto_scale_storage))
  {
    storage_count += add_energy_scales(scales,
                                       sys.thermal_storage_array,
                                       ThermalStorage::class_name.full_name(),
                                       size_of,
                                       solver_infinity,
                                       band);
    storage_count += add_energy_scales(scales,
                                       sys.hydrogen_storage_array,
                                       HydrogenStorage::class_name.full_name(),
                                       size_of,
                                       solver_infinity,
                                       band);
    storage_count += add_energy_scales(scales,
                                       sys.ammonia_storage_array,
                                       AmmoniaStorage::class_name.full_name(),
                                       size_of,
                                       solver_infinity,
                                       band);
    storage_count += add_energy_scales(scales,
                                       sys.allowance_pool_array,
                                       AllowancePool::class_name.full_name(),
                                       size_of,
                                       solver_infinity,
                                       band);
  }

  if (battery_count + storage_count > 0) {
    spdlog::info(
        "  Auto scale_storage: {} battery and {} other storage energy "
        "scale(s) computed",
        battery_count,
        storage_count);
  }
}

}  // namespace gtopt
