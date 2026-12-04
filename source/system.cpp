/**
 * @file      system.cpp
 * @brief     Header of System class methods
 * @date      Sun Mar 30 16:04:21 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module implements the methods of the System class, which represents the
 * core data.
 */

#include <algorithm>
#include <mutex>
#include <optional>
#include <set>
#include <variant>

#include <gtopt/as_label.hpp>
#include <gtopt/battery_flow_mode.hpp>
#include <gtopt/bus_island.hpp>
#include <gtopt/converter.hpp>
#include <gtopt/demand.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/generator.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/system.hpp>
#include <gtopt/utils.hpp>
#include <spdlog/spdlog.h>

namespace
{
/**
 * @brief Returns the next available UID for an element array
 * @tparam T Element type (must have .uid member)
 * @param arr Array of elements
 * @return One past the maximum existing UID, or 1 if array is empty
 */
template<typename T>
[[nodiscard]] auto next_uid(const gtopt::Array<T>& arr) -> gtopt::Uid
{
  if (arr.empty()) {
    return 1;
  }
  const auto max_it = std::ranges::max_element(
      arr, {}, [](const auto& elem) { return elem.uid; });
  return max_it->uid + 1;
}

/**
 * @brief Build a set of UIDs from an element array
 * @tparam T Element type (must have .uid member)
 * @param arr Array of elements
 * @return Set of existing UIDs
 */
template<typename T>
[[nodiscard]] auto build_uid_set(const gtopt::Array<T>& arr)
    -> std::set<gtopt::Uid>
{
  std::set<gtopt::Uid> result;
  for (const auto& elem : arr) {
    result.insert(elem.uid);
  }
  return result;
}

/**
 * @brief Build a set of names from an element array
 * @tparam T Element type (must have .name member)
 * @param arr Array of elements
 * @return Set of existing names
 */
template<typename T>
[[nodiscard]] auto build_name_set(const gtopt::Array<T>& arr)
    -> std::set<std::string>
{
  std::set<std::string> result;
  for (const auto& elem : arr) {
    result.insert(elem.name);
  }
  return result;
}

}  // namespace

namespace gtopt
{
namespace
{
/// Negate every numeric value inside an OptTBRealFieldSched, preserving
/// the variant shape (scalar → scalar, 2-D vector → 2-D vector).
/// File-backed schedules are passed through unchanged because we
/// cannot eagerly load + negate at expand time; callers that wire
/// ``charge_cost`` via a Parquet/CSV file route must already store
/// the value pre-negated (the reference itself is redirected to the
/// battery table by ``inherit_field_sched`` before this call).  Used by
/// ``expand_batteries`` to push
/// ``Battery.charge_cost`` onto the synthetic Demand.fcost as a
/// negative coefficient (so the demand-LP substitution
/// ``lcol_cost = -fcost × block_factor`` lands on a positive per-MWh
/// cost on the charging column).
[[nodiscard]] auto negate_real_sched(const OptTBRealFieldSched& src)
    -> OptTBRealFieldSched
{
  if (!src.has_value()) {
    return std::nullopt;
  }
  return std::visit(
      [](const auto& v) -> RealFieldSched2
      {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, double>) {
          return -v;
        } else if constexpr (std::is_same_v<T,
                                            std::vector<std::vector<double>>>) {
          std::vector<std::vector<double>> negated;
          negated.reserve(v.size());
          for (const auto& row : v) {
            std::vector<double> nrow;
            nrow.reserve(row.size());
            for (const auto x : row) {
              nrow.push_back(-x);
            }
            negated.push_back(std::move(nrow));
          }
          return negated;
        } else {
          return v;
        }
      },
      *src);
}
}  // namespace

void System::setup_reference_bus(const PlanningOptionsLP& options)
{
  // Mixed per-zone model: the LinDistFlow-zone buses carry no DC angle
  // columns or KVL rows (their lines get the LinDistFlow rows instead).
  if (options.ldf_mixed()) {
    for (auto& bus : bus_array) {
      if (options.ldf_zone(bus)) {
        bus.use_kirchhoff = false;
      }
    }
  }
  detect_islands_and_fix_references(bus_array, line_array, options);
}

void System::expand_batteries(bool uniform_commitment,
                              const OptName& default_flow_mode)
{
  // Battery-mode Commitments: `battery` + `mode` ->
  // indices into commitment_array (indices, not pointers: the loop
  // below appends synthesized commitments).
  const auto refers_to_battery =
      [](const Commitment& c, const Battery& bat) noexcept
  {
    if (!c.battery) {
      return false;
    }
    if (const auto* u = std::get_if<Uid>(&*c.battery)) {
      return *u == bat.uid;
    }
    const auto* n = std::get_if<Name>(&*c.battery);
    return n != nullptr && *n == bat.name;
  };
  const auto find_mode_commitment =
      [&](const Battery& bat, bool charge) -> std::optional<std::size_t>
  {
    for (std::size_t i = 0; i < commitment_array.size(); ++i) {
      const auto& c = commitment_array[i];
      if (refers_to_battery(c, bat) && c.is_charge_mode() == charge) {
        return i;
      }
    }
    return std::nullopt;
  };

  // Compute starting UIDs for auto-generated elements.
  // These must be computed before appending to avoid shifting during iteration.
  auto gen_uid = next_uid(generator_array);
  auto dem_uid = next_uid(demand_array);
  auto conv_uid = next_uid(converter_array);
  auto bus_uid = next_uid(bus_array);
  auto cmt_uid = next_uid(commitment_array);

  for (auto& battery : battery_array) {
    if (!battery.bus.has_value()) {
      continue;  // traditional multi-element definition — skip
    }
    // `single` flow mode: the battery couples to its bus directly
    // (BatteryLP), no synthetic elements.
    const auto& own_mode = battery.flow_mode;
    if (resolve_battery_flow_mode(
            own_mode ? std::optional<std::string_view> {*own_mode}
                     : std::nullopt,
            default_flow_mode
                ? std::optional<std::string_view> {*default_flow_mode}
                : std::nullopt)
        == BatteryFlowMode::single)
    {
      continue;
    }

    // Every schedule copied onto a synthesized element goes through
    // ``inherit``: inline scalars / vectors are copied verbatim, while a
    // file-backed schedule (e.g. ``"active": "act"``) is rewritten to
    // ``"Battery@act#<battery uid>"`` so the synthesized element reads the
    // Battery/<file> rows of THIS battery.  Copying the raw string would
    // make ``<bat>_gen`` look up Generator/act for its own uid (missing
    // file / "Can't find element" at LP build).  The redirect is resolved
    // lazily by the regular input path (parse_file_sched_ref), so it works
    // for every scene/phase/aperture system and shares the battery's
    // cached Arrow index — no eager table read at expansion time.
    const auto bat_uid = battery.uid;
    const auto inherit = [bat_uid](const auto& sched)
    {
      return inherit_field_sched(
          sched, Battery::class_name.full_name(), bat_uid);
    };
    const auto active = inherit(battery.active);
    // Floors gated by mode binaries (true) vs hard every-block floors.
    const bool battery_commitment = battery.commitment.value_or(false);
    // Explicit per-mode Commitments of this battery.
    const auto user_dis = find_mode_commitment(battery, false);
    const auto user_chg = find_mode_commitment(battery, true);
    // `battery_commitment_model = "commitment"`: the bool is sugar for two
    // binary mode Commitments instead of the Converter's `u_charge`.
    const bool sugar_uniform = battery_commitment && uniform_commitment;
    // The mode floor moves onto the mode's commitment (gated by its u)
    // whenever that mode is committed; otherwise it stays a hard floor.
    const bool dis_committed = battery_commitment || user_dis.has_value();
    const bool chg_committed = sugar_uniform || user_chg.has_value();

    const auto gen_name = battery.name + "_gen";
    const auto dem_name = battery.name + "_dem";
    const auto conv_name = battery.name + "_conv";

    // Determine charge bus: internal (coupled mode) or external (standalone)
    SingleId charge_bus = *battery.bus;

    if (battery.source_generator.has_value()) {
      // Generation-coupled mode: create internal bus for the charge path
      const auto int_bus_name = battery.name + "_int_bus";
      bus_array.push_back(Bus {
          .uid = bus_uid,
          .name = int_bus_name,
      });
      charge_bus = SingleId {Uid {bus_uid}};
      bus_uid++;

      // Find the referenced source generator and set its bus to the internal
      // bus, overwriting any previously set bus value.
      const auto src_id = *battery.source_generator;  // captured by value
      const auto it =
          std::ranges::find_if(generator_array,
                               [src_id](const Generator& g)
                               {
                                 if (std::holds_alternative<Uid>(src_id)) {
                                   return g.uid == std::get<Uid>(src_id);
                                 }
                                 return g.name == std::get<Name>(src_id);
                               });
      if (it != generator_array.end()) {
        it->bus = charge_bus;
      } else {
        const auto src_label = std::visit(
            [](const auto& v) { return std::format("{}", v); }, src_id);
        SPDLOG_WARN(
            "Battery '{}': source_generator '{}' not found in generator_array",
            battery.name,
            src_label);
      }
      battery.source_generator.reset();
    }

    // Discharge generator: power injected into the external bus.
    //
    // ``pmax_discharge`` (TB) → ``Generator.pmax`` — per-(stage,
    // block) operational ceiling.  ``pmin_discharge`` (TB) goes to
    // exactly ONE place, chosen by ``Battery.commitment``:
    //
    //   * unset / false: ``Generator.pmin`` — the HARD per-block floor
    //     (mirror of ``pmin_charge`` → ``Demand.lmin``).  It must NOT
    //     go to the synthesised ``Commitment.pmin``: that commitment is
    //     LP-relaxed here, and ``gen ≥ pmin·u`` / ``gen ≤ pmax·u`` with
    //     a continuous ``u ∈ [0, 1]`` admit every ``gen ∈ [0, pmax]``
    //     (take ``u = gen / pmax``), silently dropping the floor.
    //   * true: ``Commitment.pmin`` (below) — the when-discharging
    //     floor ``gen ≥ pmin·u``.  ``Generator.pmin`` stays unset, or
    //     the always-on col floor would defeat the gating.
    //
    // ``Generator.capacity`` is left unset: the default capacity
    // sentinel is ``numeric_limits<double>::max()`` (unlimited), so
    // ``block_pmax = min(stage_capacity, pmax_at) = pmax_at``.  No
    // expansion column is created (batteries express their
    // investment side via ``Battery.expcap`` on the energy axis).
    generator_array.push_back(Generator {
        .uid = gen_uid++,
        .name = gen_name,
        .active = active,
        .bus = *battery.bus,
        .pmin = dis_committed ? OptTBRealFieldSched {}
                              : inherit(battery.pmin_discharge),
        .pmax = inherit(battery.pmax_discharge),
        .gcost = to_tbstb_field_sched(inherit(battery.discharge_cost)),
    });

    // Charge demand: power absorbed from the charge bus.
    //
    // ``pmax_charge`` (TB) → ``Demand.lmax`` — per-(stage, block)
    // operational ceiling.  ``pmin_charge`` (TB) → ``Demand.lmin`` —
    // HARD per-block floor.  Mirrors UC.jl ``Maximum/Minimum charge
    // rate (MW)`` and PLEXOS ``Max/Min Load`` on the charge side.
    //
    // ``fcost`` selects between two regimes:
    //
    //   * ``Battery.charge_cost`` unset (default): pin to 0 so the
    //     synthetic demand is truly dispatchable in [0, pmax_charge]
    //     regardless of the global ``model_options.demand_fail_cost`` —
    //     otherwise a positive global default would force the LP to
    //     charge at pmax to avoid the per-MWh fail-cost penalty.
    //   * ``Battery.charge_cost`` set: negate it so the demand-LP
    //     substitution (``demand_lp.cpp::add_to_lp``) stamps the
    //     charging column with a positive cost coefficient
    //     ``lcol_cost = -fcost × block_factor = +charge_cost × ...``.
    //     LP then pays ``charge_cost`` per MWh charged, mirroring
    //     UC.jl's ``Charge cost ($/MW)`` semantics.
    OptTBRealFieldSched dem_fcost = battery.charge_cost.has_value()
        ? negate_real_sched(inherit(battery.charge_cost))
        : OptTBRealFieldSched {RealFieldSched2 {0.0}};
    demand_array.push_back(Demand {
        .uid = dem_uid++,
        .name = dem_name,
        .active = active,
        .bus = charge_bus,
        .lmax = inherit(battery.pmax_charge),
        // A charge-mode Commitment carries the floor (gated by its u).
        .lmin = chg_committed ? OptTBRealFieldSched {}
                              : inherit(battery.pmin_charge),
        .fcost = std::move(dem_fcost),
    });

    // Converter linking battery, generator, and demand.  The
    // ``commitment`` flag propagates: with it, ConverterLP gates the
    // charge demand with its own ``u_charge`` mode binary, while the
    // discharge side is gated by the synthesised ``Commitment`` on
    // ``<bat>_gen`` (see below) — the same u that powers reserve /
    // inertia / urmin-drmin gating for thermal units.
    converter_array.push_back(Converter {
        .uid = conv_uid++,
        .name = conv_name,
        .active = active,
        .battery = Name {battery.name},
        .generator = Name {gen_name},
        .demand = Name {dem_name},
        // Power-axis expansion (the battery's own fields expand energy).
        .capacity = inherit(battery.power_capacity),
        .expcap = inherit(battery.power_expcap),
        .expmod = inherit(battery.power_expmod),
        .capmax = inherit(battery.power_capmax),
        .annual_capcost = inherit(battery.power_annual_capcost),
        .annual_derating = inherit(battery.power_annual_derating),
        // One candidate project: whole modules on the energy axis imply
        // whole modules on the power axis (only acts when the converter
        // is expandable, i.e. has power_expcap / power_expmod).
        .integer_expmod = battery.integer_expmod,
        // Annuity inputs of the power axis: the battery's own private
        // rate and life apply to both axes (one candidate project).
        .overnight_capcost = inherit(battery.power_overnight_capcost),
        .economic_life = inherit(battery.economic_life),
        .wacc = inherit(battery.wacc),
        .fixed_om_cost = inherit(battery.power_fixed_om_cost),
        // Legacy `u_charge` path only; under the uniform model the charge
        // binary is the `uc_<bat>_dem` Commitment status.
        .commitment = uniform_commitment ? OptBool {} : battery.commitment,
        .exclusive_charge_discharge = battery.exclusive_charge_discharge,
        .energy_power_ratio = battery.energy_power_ratio,
    });

    // Synthesise a Commitment for the battery's discharge generator
    // UNCONDITIONALLY.  The ``<bat>_gen`` Generator always exists
    // (created above), so its companion ``uc_<bat>_gen`` Commitment
    // must always exist too: PLEXOS-derived UserConstraints routinely
    // reference ``commitment("uc_<bat>_gen").status`` for system
    // min-units / inertia rows (e.g. ``CSF_MinUnits``), and PLEXOS
    // itself synthesises an internal commitment binary from the
    // battery's ``Units`` property for every battery.  Creating it
    // only for batteries with ``pmin_*`` / ``commitment = true`` would
    // make such a UC fail with "element is missing or inactive".
    //
    // The commitment owns the ``u`` variable that gates dispatch
    // direction and reserve provision; ``Commitment.pmin`` carries
    // the per-unit Min Discharge Level (PLEXOS ``Generator.Min
    // Stable Level`` semantics).  ``relax = true`` keeps the LP path
    // LP-only (continuous ``u ∈ [0, 1]``) UNLESS the modeller opts
    // into MIP via ``Battery.commitment = true`` — then the binary
    // is honoured.  When the battery carries no commitment economics
    // (no pmin, no explicit flag) the relaxed ``u`` is free in
    // ``[0, 1]`` at zero cost, exactly mirroring PLEXOS's "Units"
    // availability flag: it provides the column UCs reference
    // without distorting the dispatch optimum.
    Commitment bat_commit {
        .uid = cmt_uid++,
        .name = "uc_" + gen_name,
        .active = active,
        .generator = Name {gen_name},
        // Honour an explicit MIP request; otherwise stay LP-relaxed
        // so the always-on synthesis adds no integer columns.
        .relax = OptBool {!battery_commitment},
    };
    // With ``Battery.commitment`` set, carry the discharge-side floor
    // as the commitment pmin (the per-unit min level WHEN
    // discharging; without it the floor is the hard
    // ``Generator.pmin`` above).  The charge side gets its own mode
    // binary in ConverterLP — the two floors must not share this u.
    //
    // Both ``Commitment.pmin`` and ``Battery.pmin_discharge`` are
    // ``OptTBRealFieldSched`` (variant of scalar / per-block vector /
    // file), so the discharge floor — scalar or full per-block
    // schedule — carries over verbatim.
    if (battery_commitment && battery.pmin_discharge.has_value()) {
      bat_commit.pmin = inherit(battery.pmin_discharge);
    }
    if (user_dis) {
      // An explicit discharge-mode Commitment replaces the synthetic one
      // (one status per mode): point it at the discharge generator.
      auto& c = commitment_array[*user_dis];
      c.generator = Name {gen_name};
      c.battery.reset();
      c.mode.reset();
      if (!c.pmin && battery.pmin_discharge) {
        c.pmin = inherit(battery.pmin_discharge);
      }
    } else {
      commitment_array.push_back(std::move(bat_commit));
    }

    // Charge mode: explicit Commitment, or the uniform-model sugar.
    if (user_chg) {
      auto& c = commitment_array[*user_chg];
      c.demand = Name {dem_name};
      c.battery.reset();
      c.mode.reset();
      if (!c.pmin && battery.pmin_charge) {
        c.pmin = inherit(battery.pmin_charge);
      }
    } else if (sugar_uniform) {
      Commitment chg_commit {
          .uid = cmt_uid++,
          .name = "uc_" + dem_name,
          .active = active,
          .demand = Name {dem_name},
          .relax = OptBool {false},
      };
      if (battery.pmin_charge) {
        chg_commit.pmin = inherit(battery.pmin_charge);
      }
      commitment_array.push_back(std::move(chg_commit));
    }

    SPDLOG_TRACE(
        std::format("Expanded battery '{}': gen='{}' dem='{}' conv='{}'",
                    battery.name,
                    gen_name,
                    dem_name,
                    conv_name));

    // Clear bus so re-expansion is idempotent
    battery.bus.reset();
  }

  // Multi-element batteries (no `bus`): resolve the remaining
  // battery-mode Commitments through the battery's Converter.  The
  // Generator / Demand bounds stay the user's (use `Commitment.pmin` with
  // `Generator.pmin` / `Demand.lmin` = 0 for a gated floor).
  for (auto& c : commitment_array) {
    if (!c.battery) {
      continue;
    }
    for (const auto& bat : battery_array) {
      if (!refers_to_battery(c, bat)) {
        continue;
      }
      const auto conv = std::ranges::find_if(
          converter_array,
          [&](const Converter& cv)
          {
            if (const auto* u = std::get_if<Uid>(&cv.battery)) {
              return *u == bat.uid;
            }
            const auto* n = std::get_if<Name>(&cv.battery);
            return n != nullptr && *n == bat.name;
          });
      if (conv == converter_array.end()) {
        break;
      }
      if (c.is_charge_mode()) {
        c.demand = conv->demand;
      } else {
        c.generator = conv->generator;
      }
      c.battery.reset();
      c.mode.reset();
      break;
    }
    if (c.battery) {
      SPDLOG_WARN(
          "Commitment '{}': battery mode could not be resolved (no such "
          "battery or no Converter links it)",
          c.name);
    }
  }
}

void System::expand_reservoir_constraints()
{
  auto seep_uid = next_uid(reservoir_seepage_array);
  auto dlim_uid = next_uid(reservoir_discharge_limit_array);
  auto pfac_uid = next_uid(reservoir_production_factor_array);

  // Build sets of existing UIDs/names for O(1) duplicate detection
  auto seep_uids = build_uid_set(reservoir_seepage_array);
  auto seep_names = build_name_set(reservoir_seepage_array);
  auto dlim_uids = build_uid_set(reservoir_discharge_limit_array);
  auto dlim_names = build_name_set(reservoir_discharge_limit_array);
  auto pfac_uids = build_uid_set(reservoir_production_factor_array);
  auto pfac_names = build_name_set(reservoir_production_factor_array);

  for (auto& rsv : reservoir_array) {
    const SingleId rsv_id {rsv.uid};

    for (auto& s : rsv.seepage) {
      if (s.uid == unknown_uid || seep_uids.contains(s.uid)) {
        s.uid = seep_uid++;
      }
      if (s.name.empty() || seep_names.contains(s.name)) {
        // `as_label(name, "seepage", uid)` formats uid via `to_chars`
        // into a stack buffer and joins all parts with the `_`
        // separator in a single allocation.  Saves the two extra
        // allocations the previous `name + "_seepage_" +
        // std::to_string(uid)` chain incurred.
        s.name = as_label(rsv.name, "seepage", s.uid);
      }
      s.reservoir = rsv_id;
      seep_uids.insert(s.uid);
      seep_names.insert(s.name);
      reservoir_seepage_array.push_back(std::move(s));
    }
    rsv.seepage.clear();

    for (auto& d : rsv.discharge_limit) {
      if (d.uid == unknown_uid || dlim_uids.contains(d.uid)) {
        d.uid = dlim_uid++;
      }
      if (d.name.empty() || dlim_names.contains(d.name)) {
        // See `as_label` rationale on the analogous seepage branch
        // above — 3 allocs → 1.
        d.name = as_label(rsv.name, "dlim", d.uid);
      }
      d.reservoir = rsv_id;
      dlim_uids.insert(d.uid);
      dlim_names.insert(d.name);
      reservoir_discharge_limit_array.push_back(std::move(d));
    }
    rsv.discharge_limit.clear();

    for (auto& p : rsv.production_factor) {
      if (p.uid == unknown_uid || pfac_uids.contains(p.uid)) {
        p.uid = pfac_uid++;
      }
      if (p.name.empty() || pfac_names.contains(p.name)) {
        // See `as_label` rationale on the analogous seepage branch
        // above — 3 allocs → 1.
        p.name = as_label(rsv.name, "pfac", p.uid);
      }
      p.reservoir = rsv_id;
      pfac_uids.insert(p.uid);
      pfac_names.insert(p.name);
      reservoir_production_factor_array.push_back(std::move(p));
    }
    rsv.production_factor.clear();
  }
}

void System::expand_emission_sources()
{
  auto src_uid = next_uid(emission_source_array);
  auto src_uids = build_uid_set(emission_source_array);
  auto src_names = build_name_set(emission_source_array);

  for (auto& gen : generator_array) {
    if (gen.emissions.empty()) {
      continue;
    }
    const SingleId gen_id {gen.uid};
    for (auto& es : gen.emissions) {
      if (es.uid == unknown_uid || src_uids.contains(es.uid)) {
        es.uid = src_uid++;
      }
      if (es.name.empty() || src_names.contains(es.name)) {
        // `as_label(gen.name, "emission", uid)` — 3 allocs → 1.  See
        // expand_reservoir_constraints() for the same idiom.
        es.name = as_label(gen.name, "emission", es.uid);
      }
      es.generator = OptSingleId {gen_id};
      src_uids.insert(es.uid);
      src_names.insert(es.name);
      emission_source_array.push_back(std::move(es));
    }
    gen.emissions.clear();
  }
}

namespace
{

/// Extract a scalar `Real` from an `Opt*FieldSched`; returns
/// `nullopt` for unset, vector, or FileSched forms.  Works on both
/// the 1D `OptTRealFieldSched` and the 2D `OptTBRealFieldSched`
/// because both wrap `FieldSched<Real, …>` — the scalar arm is
/// `Real` in either case.
template<typename T, typename Vector>
[[nodiscard]] std::optional<Real> scalar_or(
    const std::optional<FieldSched<T, Vector>>& field)
{
  if (!field.has_value() || !std::holds_alternative<T>(*field)) {
    return std::nullopt;
  }
  return std::get<T>(*field);
}

/// Resolve a `Generator.fuel` SingleId against `fuel_array`.  Returns
/// nullptr when the reference dangles (validation catches this earlier;
/// the lookup is robust against the absence of validation in tests).
[[nodiscard]] const Fuel* find_fuel(const gtopt::Array<Fuel>& fuel_array,
                                    const SingleId& ref) noexcept
{
  const auto it =
      std::ranges::find_if(fuel_array,
                           [&](const Fuel& f)
                           {
                             // get_if (non-throwing) keeps this noexcept lookup
                             // free of bad_variant_access; the alternatives are
                             // discriminated here.
                             if (const auto* uid = std::get_if<Uid>(&ref)) {
                               return f.uid == *uid;
                             }
                             const auto* name = std::get_if<Name>(&ref);
                             return name != nullptr && f.name == *name;
                           });
  return it == fuel_array.end() ? nullptr : &*it;
}

/// True when @p ref names element @p uid / @p name (Uid or Name form).
[[nodiscard]] bool refers_to(const SingleId& ref,
                             Uid uid,
                             const Name& name) noexcept
{
  if (const auto* u = std::get_if<Uid>(&ref)) {
    return *u == uid;
  }
  const auto* n = std::get_if<Name>(&ref);
  return n != nullptr && *n == name;
}

/// True when the generator connected at @p gen_bus lies in the bus scope
/// of @p zone (an empty scope covers every bus).  Both sides may use the
/// Uid or the Name form; they are resolved through @p buses.
[[nodiscard]] bool zone_covers_bus(const EmissionZone& zone,
                                   const SingleId& gen_bus,
                                   const gtopt::Array<Bus>& buses)
{
  if (zone.buses.empty()) {
    return true;
  }
  const auto bus_it = std::ranges::find_if(
      buses, [&](const Bus& b) { return refers_to(gen_bus, b.uid, b.name); });
  return std::ranges::any_of(zone.buses,
                             [&](const SingleId& ref)
                             {
                               if (bus_it != buses.end()) {
                                 return refers_to(
                                     ref, bus_it->uid, bus_it->name);
                               }
                               return ref == gen_bus;
                             });
}

/// True when some Commitment on @p gen carries a no-load fuel burn.
[[nodiscard]] bool has_noload_fuel(const gtopt::Array<Commitment>& commitments,
                                   const Generator& gen) noexcept
{
  return std::ranges::any_of(commitments,
                             [&](const Commitment& c)
                             {
                               return c.noload_fuel.value_or(0.0) != 0.0
                                   && refers_to(c.generator, gen.uid, gen.name);
                             });
}

/// Format the emission label component of an auto-generated source
/// name — uses the user-friendly `co2`/`nox`/… name when the FK is
/// a `Name`, falls back to `uid<N>` when it's a numeric `Uid`.
[[nodiscard]] std::string emission_label(const SingleId& ref)
{
  if (std::holds_alternative<Uid>(ref)) {
    return std::format("uid{}", std::get<Uid>(ref));
  }
  return std::get<Name>(ref);
}

}  // namespace

void System::fold_legacy_fuel_emission_factors()
{
  const bool any_legacy =
      std::ranges::any_of(fuel_array,
                          [](const Fuel& f)
                          {
                            return f.combustion_emission_factor.has_value()
                                || f.upstream_emission_factor.has_value();
                          });
  if (!any_legacy) {
    return;
  }

  // Ensure the CO₂ pollutant tag exists; legacy fields are CO₂-only.
  auto co2_it = std::ranges::find_if(
      emission_array, [](const Emission& e) { return e.name == "co2"; });
  if (co2_it == emission_array.end()) {
    emission_array.push_back(
        Emission {.uid = next_uid(emission_array), .name = "co2"});
    co2_it = std::prev(emission_array.end());
  }
  const auto co2_uid = co2_it->uid;

  for (auto& f : fuel_array) {
    if (!f.combustion_emission_factor.has_value()
        && !f.upstream_emission_factor.has_value())
    {
      continue;
    }

    // Name-or-uid match: an existing row may write `"emission": "co2"`.
    const auto fef_it = std::ranges::find_if(
        f.emission_factors,
        [this, co2_uid](const FuelEmissionFactor& fef)
        {
          return same_emission(
              fef.emission, SingleId {co2_uid}, emission_array);
        });

    if (fef_it == f.emission_factors.end()) {
      f.emission_factors.push_back(FuelEmissionFactor {
          .emission = SingleId {co2_uid},
          .combustion = std::move(f.combustion_emission_factor),
          .upstream = std::move(f.upstream_emission_factor),
      });
    } else {
      // Merge legacy fields into an existing CO₂ row — legacy only
      // fills slots that are currently null (new table wins on conflict).
      if (!fef_it->combustion.has_value()) {
        fef_it->combustion = std::move(f.combustion_emission_factor);
      }
      if (!fef_it->upstream.has_value()) {
        fef_it->upstream = std::move(f.upstream_emission_factor);
      }
    }

    f.combustion_emission_factor.reset();
    f.upstream_emission_factor.reset();
  }
}

void System::expand_fuel_emission_sources()
{
  if (fuel_array.empty() || generator_array.empty()
      || emission_zone_array.empty())
  {
    return;
  }

  auto src_uid = next_uid(emission_source_array);
  auto src_uids = build_uid_set(emission_source_array);
  auto src_names = build_name_set(emission_source_array);

  for (auto& gen : generator_array) {
    if (!gen.fuel.has_value()) {
      continue;
    }

    // Per-block fuel override (Issue #510 Phase 1): the synthetic
    // EmissionSource carries a per-STAGE rate, so it cannot capture
    // per-block fuel switching with full accuracy — blocks burning
    // gas vs diesel would share a single combustion factor.  Skip
    // auto-synthesis and require explicit per-block EmissionSource
    // rows for accuracy.  This mirrors the non-scalar heat_rate
    // policy below.
    if (gen.fuel_per_block.has_value()) {
      SPDLOG_WARN(
          "Generator '{}' uid={}: fuel_per_block is set — fuel-derived "
          "emission sources skipped.  Declare explicit per-block "
          "EmissionSource entries (one per fuel) to retain emission "
          "accuracy under fuel switching.",
          gen.name,
          gen.uid);
      continue;
    }

    const Fuel* fuel = find_fuel(fuel_array, *gen.fuel);
    if (fuel == nullptr || fuel->emission_factors.empty()) {
      continue;
    }

    // Rate basis.  A scalar `heat_rate` folds losslessly into a t/MWh
    // `EmissionSource.rate` (hr · hc · factor on the dispatch column).
    // Any other heat-rate shape — per-(stage, block) `heat_rate`
    // schedules or piecewise `heat_rate_segments` — is carried by a
    // FUEL-basis rate instead (`EmissionSource.fuel_rate` = hc · factor
    // [t / fuel-unit]), which EmissionSourceLP applies to the
    // generator's fuel-burn legs (`GeneratorLP::fuel_burn_legs`): the
    // per-block heat rate on the dispatch column, or the convex PWL
    // `h₁·p + Σₖ Δhₖ·s_k` including the heat-rate slack columns.
    // Exact in every case (issue #545: PLEXOS units with Load Point /
    // Heat Rate Incr segments and per-block imports were silently left
    // out of the emission accounting).
    const bool has_pw = !gen.heat_rate_segments.empty()
        && gen.heat_rate_segments.size() == gen.pmax_segments.size();
    const auto hr_opt = scalar_or(gen.heat_rate);
    // A committed no-load burn (`Commitment.noload_fuel`, PLEXOS Heat
    // Rate Base) is fuel without dispatch: only the fuel basis sees it.
    const bool fuel_basis = has_pw
        || (gen.heat_rate.has_value() && !hr_opt.has_value())
        || has_noload_fuel(commitment_array, gen);
    if (!fuel_basis && (!hr_opt.has_value() || *hr_opt == 0.0)) {
      continue;
    }
    const double hr = fuel_basis ? 1.0 : *hr_opt;

    // Unit alignment between heat_rate and emission_factor.combustion:
    //
    //   * IPCC default factors are on an ENERGY basis: tCO2 / GJ.
    //   * PLEXOS (notably the CEN-Chile convention) ships heat_rate
    //     on a FUEL-MASS basis: tonnes_coal / MWh, m³_gas / MWh, etc.,
    //     with ``Fuel.heat_content`` carrying the energy density
    //     (GJ per fuel-unit).  Verified on CEN PCP 2026-04-12:
    //     SANTA_MARIA has heat_rate=0.346 t/MWh + heat_content=25.8
    //     GJ/t → real heat-rate ≈ 8.93 GJ/MWh (matches typical coal).
    //
    // The unit-correct product is therefore:
    //   tCO2/MWh = heat_rate [unit/MWh] × heat_content [GJ/unit]
    //              × combustion [tCO2/GJ]
    //
    // When ``Fuel.heat_content`` is 0 / unset (the gtopt default for
    // fuels converted from sources that already ship heat_rate in
    // GJ/MWh — sddp2gtopt, plp2gtopt synthetic Fuels, 118-Bus virtual
    // fuel) the legacy formula stays correct.  Use 1.0 as the no-op
    // multiplier so the byte-for-byte output is unchanged for those.
    // ``heat_content`` is OptTRealFieldSched (per-stage schedulable);
    // collapse to a scalar the same way the rest of this pass treats
    // heat_rate (line 558).  Time-varying heat_content is rare in
    // practice and silently uses the scalar fallback here — declare
    // explicit EmissionSource rows for per-stage accuracy.
    const double hc_raw = scalar_or(fuel->heat_content).value_or(0.0);
    const double hc = hc_raw > 0.0 ? hc_raw : 1.0;

    for (const auto& fef : fuel->emission_factors) {
      const double combustion = scalar_or(fef.combustion).value_or(0.0);
      const double upstream = scalar_or(fef.upstream).value_or(0.0);
      if (combustion == 0.0 && upstream == 0.0) {
        continue;
      }

      // One synthesized EmissionSource per (generator, covering zone).
      // Stacked-cap users (e.g. one global CO₂ zone plus a regional
      // basket) naturally pick up one source per zone they belong to.
      for (const auto& zone : emission_zone_array) {
        // Name-or-uid match: the zone and the fuel row may refer to
        // the same pollutant by different SingleId alternatives.
        const bool covers = std::ranges::any_of(
            zone.emissions,
            [&](const EmissionZoneFactor& zef)
            {
              return same_emission(zef.emission, fef.emission, emission_array);
            });
        if (!covers || !zone_covers_bus(zone, gen.bus, bus_array)) {
          continue;
        }

        const auto sname = as_label(
            gen.name, emission_label(fef.emission), "via_fuel", zone.name);
        // Skip auto-generated duplicates — keeps the pass idempotent
        // under repeated invocation (e.g. merge → re-expand).
        if (src_names.contains(sname)) {
          continue;
        }

        while (src_uids.contains(src_uid)) {
          ++src_uid;
        }

        emission_source_array.push_back(EmissionSource {
            .uid = src_uid++,
            .name = sname,
            .generator = OptSingleId {SingleId {gen.uid}},
            .zone = SingleId {zone.uid},
            .emission = fef.emission,
            .rate = fuel_basis ? OptTRealFieldSched {}
                               : OptTRealFieldSched {hr * hc * combustion},
            .upstream_rate = (!fuel_basis && upstream != 0.0)
                ? OptTRealFieldSched {hr * hc * upstream}
                : OptTRealFieldSched {},
            .fuel_rate = fuel_basis ? OptTRealFieldSched {hc * combustion}
                                    : OptTRealFieldSched {},
            .upstream_fuel_rate = (fuel_basis && upstream != 0.0)
                ? OptTRealFieldSched {hc * upstream}
                : OptTRealFieldSched {},
        });
        src_uids.insert(emission_source_array.back().uid);
        src_names.insert(sname);
      }
    }
  }
}

void System::fold_legacy_emission_rate()
{
  // Short-circuit: if no generator has a legacy emission_rate set,
  // there's nothing to fold.
  bool any_legacy = false;
  for (const auto& gen : generator_array) {
    if (gen.emission_rate.has_value()) {
      any_legacy = true;
      break;
    }
  }
  if (!any_legacy) {
    return;
  }

  // ── Ensure the synthetic CO₂ pollutant tag exists ──────────────────
  auto co2_it = std::ranges::find_if(
      emission_array, [](const Emission& e) { return e.name == "co2"; });
  if (co2_it == emission_array.end()) {
    const auto next = next_uid(emission_array);
    emission_array.push_back(Emission {
        .uid = next,
        .name = "co2",
    });
    co2_it = std::prev(emission_array.end());
  }
  const auto co2_uid = co2_it->uid;

  // ── Ensure a CO₂-covering EmissionZone exists ──────────────────────
  // Name-or-uid match: a zone listing `"emission": "co2"` by name must
  // be reused (and its price / cap applied), not shadowed by a fresh
  // unpriced `default_co2` zone.
  auto zone_it = std::ranges::find_if(
      emission_zone_array,
      [this, co2_uid](const EmissionZone& z)
      {
        return std::ranges::any_of(z.emissions,
                                   [this, co2_uid](const EmissionZoneFactor& f)
                                   {
                                     return same_emission(f.emission,
                                                          SingleId {co2_uid},
                                                          emission_array);
                                   });
      });
  if (zone_it == emission_zone_array.end()) {
    const auto next = next_uid(emission_zone_array);
    emission_zone_array.push_back(EmissionZone {
        .uid = next,
        .name = "default_co2",
        .emissions =
            {
                {
                    .emission = SingleId {co2_uid},
                    .weight = OptReal {1.0},
                },
            },
    });
    zone_it = std::prev(emission_zone_array.end());
  }
  const auto zone_uid = zone_it->uid;

  // ── Synthesize EmissionSource rows ─────────────────────────────────
  //
  // Important: we DO NOT reset `gen.emission_rate` after folding.  A
  // generator that also has `fuel` + `heat_rate_*` set carries TWO
  // physical emission components — direct process / non-combustion
  // (this field) and fuel combustion+upstream (synthesized by
  // `expand_fuel_emission_sources`).  Both must accumulate as
  // independent EmissionSource rows, not overwrite each other.
  // Idempotency is preserved by skipping when an EmissionSource with
  // the canonical legacy name already exists, so re-running the fold
  // (e.g. after a `merge`) does not duplicate rows.
  auto src_uid = next_uid(emission_source_array);
  auto src_uids = build_uid_set(emission_source_array);
  auto src_names = build_name_set(emission_source_array);

  for (auto& gen : generator_array) {
    if (!gen.emission_rate.has_value()) {
      continue;
    }
    const auto& legacy = *gen.emission_rate;

    // Downgrade `OptTBRealFieldSched` → `OptTRealFieldSched`.  Only
    // the scalar case is folded losslessly; vector and FileSched
    // require manual migration (we emit a one-shot warning and skip).
    OptTRealFieldSched rate;
    if (std::holds_alternative<Real>(legacy)) {
      rate = OptTRealFieldSched {std::get<Real>(legacy)};
    } else {
      SPDLOG_WARN(
          "Generator '{}' (uid={}): legacy emission_rate has "
          "non-scalar shape — skipped by auto-fold.  Replace with an "
          "explicit `emission_source_array` entry to keep the "
          "per-block / file-backed rate.",
          gen.name,
          gen.uid);
      continue;
    }

    auto sname = as_label(gen.name, "co2_legacy");
    // Idempotency: the legacy field is intentionally left populated,
    // so without a name-dedup the second call would re-add the row.
    if (src_names.contains(sname)) {
      continue;
    }

    while (src_uids.contains(src_uid)) {
      ++src_uid;
    }
    src_uids.insert(src_uid);
    src_names.insert(sname);

    emission_source_array.push_back(EmissionSource {
        .uid = src_uid++,
        .name = std::move(sname),
        .generator = OptSingleId {SingleId {gen.uid}},
        .zone = SingleId {zone_uid},
        .emission = SingleId {co2_uid},
        .rate = std::move(rate),
    });
  }
}

void System::fold_legacy_profiles()
{
  capacity_profile_array.reserve(capacity_profile_array.size()
                                 + generator_profile_array.size()
                                 + demand_profile_array.size());

  for (auto& gp : generator_profile_array) {
    capacity_profile_array.push_back(CapacityProfile {
        .uid = gp.uid,
        .name = std::move(gp.name),
        .active = std::move(gp.active),
        .owner_kind = ProfileOwnerKind::Generator,
        .owner = std::move(gp.generator),
        .profile = std::move(gp.profile),
        .scost = std::move(gp.scost),
    });
  }
  generator_profile_array.clear();

  for (auto& dp : demand_profile_array) {
    capacity_profile_array.push_back(CapacityProfile {
        .uid = dp.uid,
        .name = std::move(dp.name),
        .active = std::move(dp.active),
        .owner_kind = ProfileOwnerKind::Demand,
        .owner = std::move(dp.demand),
        .profile = std::move(dp.profile),
        .scost = std::move(dp.scost),
    });
  }
  demand_profile_array.clear();
}

// `sys` is consumed member-by-member via std::move on each field — the
// check only sees ``std::move(sys.foo)``, not ``std::move(sys)``.
// NOLINTNEXTLINE(cppcoreguidelines-rvalue-reference-param-not-moved)
void System::merge(System&& sys)
{
  if (!sys.name.empty()) {
    name = std::move(sys.name);
  }

  if (!sys.version.empty()) {
    version = std::move(sys.version);
  }

  gtopt::merge(bus_array, std::move(sys.bus_array));
  gtopt::merge(demand_array, std::move(sys.demand_array));
  gtopt::merge(generator_array, std::move(sys.generator_array));
  gtopt::merge(line_array, std::move(sys.line_array));

  gtopt::merge(generator_profile_array, std::move(sys.generator_profile_array));
  gtopt::merge(demand_profile_array, std::move(sys.demand_profile_array));
  gtopt::merge(capacity_profile_array, std::move(sys.capacity_profile_array));

  gtopt::merge(battery_array, std::move(sys.battery_array));
  gtopt::merge(capacitor_array, std::move(sys.capacitor_array));
  gtopt::merge(converter_array, std::move(sys.converter_array));
  gtopt::merge(lng_terminal_array, std::move(sys.lng_terminal_array));
  gtopt::merge(gas_node_array, std::move(sys.gas_node_array));
  gtopt::merge(gas_supply_array, std::move(sys.gas_supply_array));
  gtopt::merge(gas_demand_array, std::move(sys.gas_demand_array));
  gtopt::merge(gas_pipe_array, std::move(sys.gas_pipe_array));
  gtopt::merge(gas_compressor_array, std::move(sys.gas_compressor_array));
  gtopt::merge(gas_turbine_array, std::move(sys.gas_turbine_array));

  gtopt::merge(reserve_zone_array, std::move(sys.reserve_zone_array));
  gtopt::merge(reserve_provision_array, std::move(sys.reserve_provision_array));
  gtopt::merge(fuel_array, std::move(sys.fuel_array));
  gtopt::merge(emission_array, std::move(sys.emission_array));
  gtopt::merge(emission_zone_array, std::move(sys.emission_zone_array));
  gtopt::merge(emission_source_array, std::move(sys.emission_source_array));
  // Multi-carrier family (thermal / hydrogen / ammonia nodes, storages,
  // offtakes, converters) and allowance pools.  Omitting any of these
  // silently drops the elements from every case loaded through the
  // planning-file merge path (standalone binary).
  gtopt::merge(thermal_node_array, std::move(sys.thermal_node_array));
  gtopt::merge(thermal_storage_array, std::move(sys.thermal_storage_array));
  gtopt::merge(hydrogen_node_array, std::move(sys.hydrogen_node_array));
  gtopt::merge(hydrogen_storage_array, std::move(sys.hydrogen_storage_array));
  gtopt::merge(hydrogen_demand_array, std::move(sys.hydrogen_demand_array));
  gtopt::merge(reserve_market_array, std::move(sys.reserve_market_array));
  gtopt::merge(ammonia_node_array, std::move(sys.ammonia_node_array));
  gtopt::merge(ammonia_storage_array, std::move(sys.ammonia_storage_array));
  gtopt::merge(carrier_converter_array, std::move(sys.carrier_converter_array));
  gtopt::merge(allowance_pool_array, std::move(sys.allowance_pool_array));
  gtopt::merge(commitment_array, std::move(sys.commitment_array));
  gtopt::merge(simple_commitment_array, std::move(sys.simple_commitment_array));
  gtopt::merge(line_commitment_array, std::move(sys.line_commitment_array));
  gtopt::merge(contingency_array, std::move(sys.contingency_array));

  gtopt::merge(inertia_zone_array, std::move(sys.inertia_zone_array));
  gtopt::merge(inertia_provision_array, std::move(sys.inertia_provision_array));

  gtopt::merge(junction_array, std::move(sys.junction_array));
  gtopt::merge(waterway_array, std::move(sys.waterway_array));
  gtopt::merge(flow_array, std::move(sys.flow_array));
  gtopt::merge(reservoir_array, std::move(sys.reservoir_array));
  gtopt::merge(reservoir_seepage_array, std::move(sys.reservoir_seepage_array));
  gtopt::merge(reservoir_discharge_limit_array,
               std::move(sys.reservoir_discharge_limit_array));
  gtopt::merge(turbine_array, std::move(sys.turbine_array));
  gtopt::merge(pump_array, std::move(sys.pump_array));
  gtopt::merge(reservoir_production_factor_array,
               std::move(sys.reservoir_production_factor_array));

  gtopt::merge(flow_right_array, std::move(sys.flow_right_array));
  gtopt::merge(volume_right_array, std::move(sys.volume_right_array));

  gtopt::merge(user_param_array, std::move(sys.user_param_array));
  gtopt::merge(decision_variable_array, std::move(sys.decision_variable_array));
  gtopt::merge(plant_array, std::move(sys.plant_array));
  gtopt::merge(future_cost_array, std::move(sys.future_cost_array));
  gtopt::merge(user_constraint_array, std::move(sys.user_constraint_array));
  gtopt::merge(user_model_array, std::move(sys.user_model_array));

  if (sys.user_constraint_file.has_value()) {
    user_constraint_file = std::move(sys.user_constraint_file);
  }

  if (!sys.user_constraint_files.empty()) {
    for (auto& f : sys.user_constraint_files) {
      user_constraint_files.push_back(std::move(f));
    }
  }
}

void System::fold_legacy_simple_commitments()
{
  if (simple_commitment_array.empty()) {
    return;
  }
  static std::once_flag warned;
  std::call_once(
      warned,
      []
      {
        spdlog::warn(
            "simple_commitment_array is deprecated: each SimpleCommitment is "
            "read as a Commitment (dispatch_pmin -> pmin; the generator's "
            "pmin becomes the commitment's conditional minimum).  Use "
            "commitment_array; on non-chronological stages a Commitment "
            "uses the same per-block formulation");
      });

  Uid next_uid {0};
  std::set<Uid> taken;
  for (const auto& c : commitment_array) {
    taken.insert(c.uid);
    next_uid = std::max(next_uid, c.uid);
  }

  commitment_array.reserve(commitment_array.size()
                           + simple_commitment_array.size());
  for (auto& sc : simple_commitment_array) {
    auto pmin = std::move(sc.dispatch_pmin);
    for (auto& gen : generator_array) {
      if (!refers_to(sc.generator, gen.uid, gen.name)) {
        continue;
      }
      if (gen.pmin.has_value() && !gen.pmin_fcost.has_value()) {
        if (!pmin.has_value()) {
          pmin = std::move(gen.pmin);
        }
        gen.pmin.reset();
      }
      break;
    }

    auto uid = sc.uid;
    if (taken.contains(uid)) {
      uid = ++next_uid;
      spdlog::warn(
          "SimpleCommitment '{}': uid {} is already used by a Commitment; "
          "folded with uid {}",
          sc.name,
          sc.uid,
          uid);
    }
    taken.insert(uid);
    next_uid = std::max(next_uid, uid);

    commitment_array.push_back(Commitment {
        .uid = uid,
        .name = std::move(sc.name),
        .active = std::move(sc.active),
        .generator = std::move(sc.generator),
        .pmin = std::move(pmin),
        .relax = sc.relax,
        .must_run = sc.must_run,
    });
  }
  simple_commitment_array.clear();
}

}  // namespace gtopt
