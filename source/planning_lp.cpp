/**
 * @file      planning_lp.cpp
 * @brief     Implementation of linear programming planning
 * @date      Sun Apr  6 22:05:37 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <mutex>
#include <numbers>
#include <optional>
#include <ranges>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#  include <arrow/compute/api.h>
#endif
#include <gtopt/ac_check.hpp>
#include <gtopt/ac_opf_system.hpp>
#include <gtopt/array_index_traits.hpp>
#include <gtopt/as_label.hpp>
#include <gtopt/battery.hpp>
#include <gtopt/build_info.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/bus.hpp>
#include <gtopt/commitment.hpp>
#include <gtopt/commitment_guard.hpp>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/constraint_names.hpp>
#include <gtopt/contingency_check.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/gas_slp.hpp>
#include <gtopt/generator.hpp>
#include <gtopt/kirchhoff_cycle_basis.hpp>
#include <gtopt/lindistflow_ac.hpp>
#include <gtopt/line.hpp>
#include <gtopt/line_losses.hpp>
#include <gtopt/lng_terminal.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_debug_writer.hpp>
#include <gtopt/lp_name_spill.hpp>
#include <gtopt/lp_scales.hpp>
#include <gtopt/memory_compress.hpp>
#include <gtopt/memory_monitor.hpp>
#include <gtopt/output_scene_sink.hpp>
#include <gtopt/output_write_status.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_method.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/pricing_mode.hpp>
#include <gtopt/reserve_market_lp.hpp>
#include <gtopt/reservoir.hpp>
#include <gtopt/risk_measure_lp.hpp>
#include <gtopt/scope_exit.hpp>
#include <gtopt/signal_manager.hpp>
#include <gtopt/simple_commitment.hpp>
#include <gtopt/solution_csv.hpp>
#include <gtopt/solver_monitor.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/spill_store.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_file_loader.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/user_constraint_lp.hpp>
#include <gtopt/validate_planning.hpp>
#include <gtopt/warn_once.hpp>
#include <gtopt/work_pool.hpp>

namespace gtopt
{

// `--memory-limit` is enforced entirely inside the pool factories
// (`make_solver_work_pool` / `make_sddp_work_pool`): worker threads always
// run at the full CPU ceiling (decoupled from memory throttling for
// deadlock-freedom), and the limit is enforced by the live measured-memory
// DISPATCH gate in `BasicWorkPool::can_dispatch_task` (idle-floor + measured
// marginal per-task cost + rate-limited admission).  There are NO a-priori
// per-task size estimates anywhere — this replaced the hardcoded
// kBaselineReservedMB / kLpBuildPerTaskMB / kWriteOutPerTaskMB constants
// that systematically mis-estimated on larger models.

// ── Line impedance validation helpers ─────────────────────────────────────

namespace
{
// Representative scalar voltage for a line: the per-unit default 1.0 when
// unset; the max non-zero entry of a vector schedule (→ smallest per-unit
// ratio → most conservative legitimacy probe); std::nullopt for a FileSched
// (cannot be validated statically).  Shared by the reactance (DC promotion)
// and resistance (lossless promotion) validators.
[[nodiscard]] std::optional<double> line_repr_voltage(const Line& line)
{
  if (!line.voltage.has_value()) {
    return 1.0;
  }
  const auto& sched = *line.voltage;
  if (std::holds_alternative<double>(sched)) {
    return std::get<double>(sched);
  }
  if (std::holds_alternative<std::vector<double>>(sched)) {
    double v_max = 0.0;
    for (const double v : std::get<std::vector<double>>(sched)) {
      v_max = std::max(v_max, std::abs(v));
    }
    return v_max > 0.0 ? std::optional<double> {v_max} : std::nullopt;
  }
  return std::nullopt;
}

// Per-unit reactance |X/V²| of a line for the tie-floor medians: the scalar
// or first nonzero entry of an inline schedule, at `line_repr_voltage`;
// nullopt for an unset / zero / file-backed reactance or voltage.
[[nodiscard]] std::optional<double> line_reactance_pu(const Line& line)
{
  if (!line.reactance.has_value()) {
    return std::nullopt;
  }
  const auto v_opt = line_repr_voltage(line);
  if (!v_opt.has_value() || *v_opt == 0.0) {
    return std::nullopt;
  }
  const double v_sq = *v_opt * *v_opt;
  const auto& sched = *line.reactance;
  double x = 0.0;
  if (const auto* xs_scalar = std::get_if<double>(&sched)) {
    x = *xs_scalar;
  } else if (const auto* xv = std::get_if<std::vector<double>>(&sched)) {
    const auto it =
        std::ranges::find_if(*xv, [](double val) { return val != 0.0; });
    x = (it != xv->end()) ? *it : 0.0;
  }
  const double pu = std::abs(x / v_sq);
  if (pu > 0.0 && std::isfinite(pu)) {
    return pu;
  }
  return std::nullopt;
}

// Voltage level of the per-level tie floor: the line voltage rounded to
// 1e-6 kV, so converter round-off does not split a level.
[[nodiscard]] double tie_floor_level_key(double v)
{
  constexpr double kResolution = 1e6;
  return std::round(std::abs(v) * kResolution) / kResolution;
}

// `tiny_reactance_rel_scope = voltage_level` (the default).
[[nodiscard]] bool tiny_reactance_per_level(const Planning& planning)
{
  return planning.options.model_options.tiny_reactance_rel_scope
             .and_then([](const auto& name)
                       { return enum_from_name<TinyReactanceRelScope>(name); })
             .value_or(PlanningOptionsLP::default_tiny_reactance_rel_scope)
      == TinyReactanceRelScope::voltage_level;
}

// Rewrite to 0, in place, any per-unit schedule entry whose |value/V²| is below
// `threshold` on the `member` schedule of every line.  Returns the number of
// lines touched.  `what`/`action` flavour the warning text.  Backs both
// `validate_line_reactance` (member = &Line::reactance, the LP assembler then
// drops the θ-row) and `validate_line_resistance` (member = &Line::resistance,
// the loss assembler then takes its `R ≤ 0 → lossless` path and omits the
// loss-PWL).  The coefficient driven by `|value/V²|` is `∝ 1/(value/V²)`, so
// the dimensionally-correct probe is the per-unit ratio, not the raw value.
// `threshold_of(line)` gives the line's threshold (a per-level tie floor,
// or one scalar for every line).
[[nodiscard]] std::size_t clamp_line_pu_schedule_below(
    Planning& planning,
    const std::function<double(const Line&)>& threshold_of,
    OptTRealFieldSched Line::* member,
    std::string_view what,
    std::string_view action)
{
  std::size_t clamped = 0;
  for (auto& line : planning.system.line_array) {
    auto& opt = line.*member;
    if (!opt.has_value()) {
      continue;
    }
    const double threshold = threshold_of(line);
    const auto v_opt = line_repr_voltage(line);
    if (!v_opt.has_value() || *v_opt == 0.0) {
      continue;  // unable to compute per-unit ratio — skip.
    }
    const double v = *v_opt;
    const double v_sq = v * v;
    auto& sched = *opt;

    // Scalar schedule.
    if (std::holds_alternative<double>(sched)) {
      const double val = std::get<double>(sched);
      const double pu = val / v_sq;
      if (val != 0.0 && std::abs(pu) < threshold) {
        SPDLOG_WARN(
            "(line_{0}) Line '{1}' (uid={2}): per-unit {0} {0}/V²={3:.3e} "
            "({0}={4:.3e}, V={5:.3e}) is below {6:.0e} — clamping to 0 ({7}).",
            what,
            line.name,
            line.uid,
            pu,
            val,
            v,
            threshold,
            action);
        sched = 0.0;
        ++clamped;
      }
      continue;
    }

    // Vector schedule: clamp any offending entry in place.
    if (std::holds_alternative<std::vector<double>>(sched)) {
      auto& vec = std::get<std::vector<double>>(sched);
      bool any_small = false;
      double min_bad = std::numeric_limits<double>::infinity();
      for (auto& val : vec) {
        const double pu = val / v_sq;
        if (val != 0.0 && std::abs(pu) < threshold) {
          any_small = true;
          min_bad = std::min(min_bad, std::abs(pu));
          val = 0.0;
        }
      }
      if (any_small) {
        SPDLOG_WARN(
            "(line_{0}) Line '{1}' (uid={2}): {0} schedule has per-unit "
            "entries below {3:.0e} (min {0}/V²={4:.3e}, V={5:.3e}) — clamped "
            "to 0 ({6}).",
            what,
            line.name,
            line.uid,
            threshold,
            min_bad,
            v,
            action);
        ++clamped;
      }
      continue;
    }

    // FileSched — can't validate statically; leave alone.
  }
  return clamped;
}

/// True when both endpoint buses of `line` pin `reference_theta` to
/// angles that a zero-impedance tie (`θ_b − θ_a = −φ`) cannot satisfy.
/// A non-scalar phase shift is checked as `φ = 0`.
[[nodiscard]] bool tie_conflicts_with_reference_theta(const Line& line,
                                                      const Bus* bus_a,
                                                      const Bus* bus_b)
{
  if (bus_a == nullptr || bus_b == nullptr || !bus_a->reference_theta
      || !bus_b->reference_theta)
  {
    return false;
  }
  double phi_deg = 0.0;
  if (line.phase_shift_deg.has_value()
      && std::holds_alternative<double>(*line.phase_shift_deg))
  {
    phi_deg = std::get<double>(*line.phase_shift_deg);
  }
  const double phi_rad = phi_deg * std::numbers::pi / 180.0;
  constexpr double kAngleTol = 1e-9;
  return std::abs(*bus_b->reference_theta - *bus_a->reference_theta + phi_rad)
      > kAngleTol;
}

/// Smallest |X/V²| among the statically known reactance entries of `line`
/// that make it a zero-impedance tie (`X = 0`, or `0 < |X/V²| <
/// threshold`), or nullopt when the line has no such entry.  File-backed
/// schedules cannot be inspected here (the KVL assemblers still classify
/// their per-stage values).
[[nodiscard]] std::optional<double> tie_reactance_pu(const Line& line,
                                                     double threshold)
{
  if (!line.reactance.has_value()) {
    return std::nullopt;
  }
  const auto v_opt = line_repr_voltage(line);
  const double v = (v_opt.has_value() && *v_opt != 0.0) ? *v_opt : 1.0;
  const auto tie_pu = [&](double x) -> std::optional<double>
  {
    const double pu = std::abs(x / (v * v));
    if (x == 0.0 || (threshold > 0.0 && pu < threshold)) {
      return pu;
    }
    return std::nullopt;
  };
  const auto& sched = *line.reactance;
  if (const auto* xs = std::get_if<double>(&sched)) {
    return tie_pu(*xs);
  }
  if (const auto* xv = std::get_if<std::vector<double>>(&sched)) {
    std::optional<double> min_pu;
    for (const double x : *xv) {
      if (const auto pu = tie_pu(x)) {
        min_pu = std::min(min_pu.value_or(*pu), *pu);
      }
    }
    return min_pu;
  }
  return std::nullopt;
}

/// True when the line's reactance is statically known and EXACTLY zero
/// everywhere (scalar `0`, or every entry of an inline schedule `0`): a
/// declared zero-impedance tie (bus coupler, PLP/PSR auxiliary-bus link).
/// Converters write ties this way on purpose, so it is logged at info;
/// only nonzero sub-threshold values (ambiguous data) are warned about.
[[nodiscard]] bool is_declared_tie(const Line& line)
{
  if (!line.reactance.has_value()) {
    return false;
  }
  const auto& sched = *line.reactance;
  if (const auto* xs = std::get_if<double>(&sched)) {
    return *xs == 0.0;
  }
  if (const auto* xv = std::get_if<std::vector<double>>(&sched)) {
    return !xv->empty()
        && std::ranges::all_of(*xv, [](double x) { return x == 0.0; });
  }
  return false;
}

// Raw-MW threshold below which a nonzero power/transmission bound is treated as
// degenerate noise and rewritten to exactly 0.0.  Unlike the per-unit X/R
// thresholds (which scale by V² and are exposed as model_options knobs), MW
// bounds carry no voltage so the probe is the raw value directly, and the
// threshold is a fixed compile-time constant — these bounds are physical MW and
// 1e-4 MW (= 0.1 W) is unambiguously "should be zero".  Clamping the tiny
// nonzero value to *exactly* zero lets the LP-assembly zero-column/row skip
// eliminate the dead column/row cleanly (see source/*_lp.cpp).
constexpr double k_power_bound_threshold = 1e-4;

// Auto `scale_theta = 1 / (k_theta_auto_divisor · median(X/V²))`.  θ is a
// node potential accumulating ~D line drops to the reference bus, so
// 1/median(X/V²) leaves θ_LP ~D× the line flows; ≈√D (D ≈ 8-10 on the
// Chilean system) balances it — see PlanningLP::auto_scale_theta.
constexpr double k_theta_auto_divisor = 3.0;

// Rewrite to 0, in place, any nonzero schedule entry whose |value| is below
// `threshold` on the `member` schedule of every element in `array`.  Returns
// the number of elements touched.  Handles the three `OptTBRealFieldSched`
// alternatives: scalar `double`, 2-D `vector<vector<double>>` (each entry
// clamped), and `FileSched` (skipped — can't validate statically).  Warns once
// per element, mirroring `clamp_line_pu_schedule_below`.  `kind`/`field`
// flavour the warning text (e.g. "Generator"/"pmax").
template<class Element>
[[nodiscard]] std::size_t clamp_tb_sched_below(
    std::vector<Element>& array,
    double threshold,
    OptTBRealFieldSched Element::* member,
    std::string_view kind,
    std::string_view field)
{
  std::size_t clamped = 0;
  for (auto& elem : array) {
    auto& opt = elem.*member;
    if (!opt.has_value()) {
      continue;
    }
    auto& sched = *opt;

    // Scalar schedule.
    if (std::holds_alternative<double>(sched)) {
      const double val = std::get<double>(sched);
      if (val != 0.0 && std::abs(val) < threshold) {
        SPDLOG_WARN(
            "({0}_{1}) {0} '{2}' (uid={3}): {1}={4:.3e} MW is below {5:.0e} "
            "MW — clamping to 0.",
            kind,
            field,
            elem.name,
            elem.uid,
            val,
            threshold);
        sched = 0.0;
        ++clamped;
      }
      continue;
    }

    // 2-D vector schedule: clamp any offending entry in place.
    if (std::holds_alternative<std::vector<std::vector<double>>>(sched)) {
      auto& mat = std::get<std::vector<std::vector<double>>>(sched);
      bool any_small = false;
      double min_bad = std::numeric_limits<double>::infinity();
      for (auto& row : mat) {
        for (auto& val : row) {
          if (val != 0.0 && std::abs(val) < threshold) {
            any_small = true;
            min_bad = std::min(min_bad, std::abs(val));
            val = 0.0;
          }
        }
      }
      if (any_small) {
        SPDLOG_WARN(
            "({0}_{1}) {0} '{2}' (uid={3}): {1} schedule has entries below "
            "{4:.0e} MW (min |{1}|={5:.3e}) — clamped to 0.",
            kind,
            field,
            elem.name,
            elem.uid,
            threshold,
            min_bad);
        ++clamped;
      }
      continue;
    }

    // FileSched — can't validate statically; leave alone.
  }
  return clamped;
}

/// Battery unit commitment under a decomposition method (SDDP /
/// cascade).  The legacy always-on `battery_commitment_synthetic` is
/// never honoured there (it only adds dead u columns and gate rows to
/// every phase LP and lengthens the warm dual aperture chain): warn once
/// that it is ignored.  `Battery.commitment = true` or an explicit
/// battery-mode Commitment stay the modeller's choice: warn once that
/// battery UC turns the phase LPs into MIPs (LP-relaxed in continuous
/// phases).
void warn_battery_commitment_under_decomposition(
    const System& system, const PlanningOptionsLP& options)
{
  const auto method = options.method_type_enum();
  if (method == MethodType::monolithic) {
    return;
  }
  if (options.battery_commitment_synthetic_requested()) {
    SPDLOG_WARN(
        "model_options.battery_commitment_synthetic = true is ignored under "
        "method = {}: no synthetic uc_<bat>_gen is created for batteries "
        "without Battery.commitment or an explicit battery-mode Commitment",
        enum_name(method));
  }
  const auto bat_uc = std::ranges::count_if(
      system.battery_array,
      [&](const Battery& bat)
      {
        return bat.commitment.value_or(false)
            || std::ranges::any_of(
                   system.commitment_array,
                   [&](const Commitment& c)
                   {
                     if (!c.battery) {
                       return false;
                     }
                     if (const auto* u = std::get_if<Uid>(&*c.battery)) {
                       return *u == bat.uid;
                     }
                     const auto* n = std::get_if<Name>(&*c.battery);
                     return n != nullptr && *n == bat.name;
                   });
      });
  if (bat_uc > 0) {
    SPDLOG_WARN(
        "{} battery(ies) carry unit commitment (Battery.commitment or a "
        "battery-mode Commitment) under method = {}: their mode binaries "
        "make the phase LPs MIPs (LP-relaxed in continuous phases)",
        bat_uc,
        enum_name(method));
  }
}

}  // namespace

// ── Synthesized-commitment guard (commitment_guard.hpp) ────────────────

namespace
{
/// True when @p c names @p bat through its `battery` field.
[[nodiscard]] bool commitment_refers_to_battery(const Commitment& c,
                                                const Battery& bat) noexcept
{
  if (!c.battery) {
    return false;
  }
  if (const auto* u = std::get_if<Uid>(&*c.battery)) {
    return *u == bat.uid;
  }
  const auto* n = std::get_if<Name>(&*c.battery);
  return n != nullptr && *n == bat.name;
}
}  // namespace

[[nodiscard]] std::unordered_set<std::string> declared_commitment_names(
    const System& system)
{
  std::unordered_set<std::string> names;
  for (const auto& c : system.commitment_array) {
    names.emplace(c.name);
  }
  for (const auto& sc : system.simple_commitment_array) {
    names.emplace(sc.name);
  }
  for (const auto& bat : system.battery_array) {
    const bool asks = bat.commitment.value_or(false)
        || std::ranges::any_of(
                          system.commitment_array,
                          [&](const Commitment& c)
                          { return commitment_refers_to_battery(c, bat); });
    if (asks) {
      names.emplace(std::format("uc_{}_gen", bat.name));
      names.emplace(std::format("uc_{}_dem", bat.name));
    }
  }
  return names;
}

// Hard guard, see commitment_guard.hpp.
void check_no_synthesized_commitment(
    const System& system,
    const std::unordered_set<std::string>& declared,
    MethodType method)
{
  if (method == MethodType::monolithic) {
    return;
  }
  std::vector<std::string_view> extra;
  for (const auto& c : system.commitment_array) {
    if (!declared.contains(c.name)) {
      extra.emplace_back(c.name);
    }
  }
  if (extra.empty()) {
    return;
  }
  throw std::runtime_error(std::format(
      "{} Commitment(s) synthesized under method = {} that the input does "
      "not declare (first: '{}'): a decomposition LP must carry no "
      "commitment the case did not ask for (declare it in "
      "commitment_array or set Battery.commitment)",
      extra.size(),
      enum_name(method),
      extra.front()));
}

// ── LinDistFlow line classification (static passes) ─────────────────────

namespace
{
/// Value of a stage schedule as the static passes read it: unset →
/// nullopt, a scalar, or the first entry of an inline vector.  False for a
/// file-backed schedule (unknown before the LP is built).
[[nodiscard]] bool static_stage_value(const OptTRealFieldSched& field,
                                      std::optional<double>& out)
{
  out.reset();
  if (!field.has_value()) {
    return true;
  }
  if (const auto* v = std::get_if<double>(&*field)) {
    out = *v;
    return true;
  }
  if (const auto* vec = std::get_if<std::vector<double>>(&*field)) {
    if (!vec->empty()) {
      out = vec->front();
    }
    return true;
  }
  return false;
}

/// LinDistFlow branches and ties of a planning, before the LP exists:
/// `PlanningOptionsLP::ldf_branch` / `LineLP::ldf_tie` on the planning's
/// buses and the lines' first-stage values.  Inactive (every test false)
/// unless `network_model = "lindistflow"` on a multi-bus network.
class LdfLineClassifier
{
public:
  explicit LdfLineClassifier(const Planning& planning)
      : m_opts_(planning.options)
  {
    if (!m_opts_.use_lindistflow()) {
      return;
    }
    m_active_ = true;
    for (const auto& bus : planning.system.bus_array) {
      m_by_uid_.emplace(bus.uid, &bus);
      if (!bus.name.empty()) {
        m_by_name_.emplace(bus.name, &bus);
      }
    }
  }

  [[nodiscard]] bool active() const noexcept { return m_active_; }
  [[nodiscard]] const PlanningOptionsLP& options() const noexcept
  {
    return m_opts_;
  }

  /// The receiving bus of a LinDistFlow branch, else nullptr.
  [[nodiscard]] const Bus* branch_bus_b(const Line& line) const
  {
    if (!m_active_) {
      return nullptr;
    }
    const Bus* a = find(line.bus_a);
    const Bus* b = find(line.bus_b);
    if (a == nullptr || b == nullptr || !m_opts_.ldf_branch(*a, *b)) {
      return nullptr;
    }
    return b;
  }

  /// A LinDistFlow branch (LinDistFlow rows, no θ / KVL row).
  [[nodiscard]] bool branch(const Line& line) const
  {
    return branch_bus_b(line) != nullptr;
  }

  /// A LinDistFlow branch collapsed to a zero-impedance tie; false when
  /// R, X or V is file-backed (`known` false then).
  [[nodiscard]] bool tie(const Line& line, bool* known = nullptr) const
  {
    if (known != nullptr) {
      *known = true;
    }
    const Bus* b = branch_bus_b(line);
    if (b == nullptr) {
      return false;
    }
    std::optional<double> r;
    std::optional<double> x;
    std::optional<double> v;
    if (!static_stage_value(line.resistance, r)
        || !static_stage_value(line.reactance, x)
        || !static_stage_value(line.voltage, v))
    {
      if (known != nullptr) {
        *known = false;
      }
      return false;
    }
    return m_opts_.ldf_tie(r, x, v, b->voltage.value_or(1.0));
  }

private:
  [[nodiscard]] const Bus* find(const SingleId& sid) const
  {
    if (const auto* uid = std::get_if<Uid>(&sid)) {
      const auto it = m_by_uid_.find(*uid);
      return it != m_by_uid_.end() ? it->second : nullptr;
    }
    const auto it = m_by_name_.find(std::get<Name>(sid));
    return it != m_by_name_.end() ? it->second : nullptr;
  }

  PlanningOptionsLP m_opts_;
  bool m_active_ {false};
  std::unordered_map<Uid, const Bus*> m_by_uid_;
  std::unordered_map<std::string_view, const Bus*> m_by_name_;
};
}  // namespace

void PlanningLP::ldf_tie_level_floors(Planning& planning)
{
  auto& mo = planning.options.model_options;
  mo.ldf_tie_floor_levels.clear();
  const LdfLineClassifier ldf {planning};
  const auto& opts = ldf.options();
  if (!ldf.active() || opts.tiny_reactance_mode() != TinyReactanceMode::tie
      || opts.ldf_tie_floor() != LdfTieFloor::level)
  {
    return;
  }
  const double abs_floor = opts.dc_line_reactance_threshold();
  const double rel = mo.tiny_reactance_rel_threshold.value_or(
      PlanningOptionsLP::default_tiny_reactance_rel_threshold);
  if (!(rel > 0.0)) {
    return;
  }
  // |Z|/V² of every LinDistFlow line with static R, X, V, by the voltage
  // level its rows use (`PlanningOptionsLP::ldf_class_voltage`).
  std::map<double, std::vector<double>> by_level;
  for (const auto& line : planning.system.line_array) {
    const Bus* b = ldf.branch_bus_b(line);
    if (b == nullptr) {
      continue;
    }
    std::optional<double> r;
    std::optional<double> x;
    std::optional<double> v;
    if (!static_stage_value(line.resistance, r)
        || !static_stage_value(line.reactance, x)
        || !static_stage_value(line.voltage, v))
    {
      continue;
    }
    const double vkv = opts.ldf_class_voltage(v, b->voltage.value_or(1.0));
    const double key = vkv > 0.0 ? vkv : 1.0;
    const double z = std::hypot(r.value_or(0.0), x.value_or(0.0)) / (key * key);
    if (z > 0.0 && std::isfinite(z)) {
      by_level[tie_floor_level_key(key)].push_back(z);
    }
  }
  std::string listed;
  std::size_t n_raised = 0;
  constexpr std::size_t kMaxLevelsListed = 8;
  for (auto& [level, zs] : by_level) {
    const auto mid = zs.size() / 2;
    std::ranges::nth_element(zs, zs.begin() + static_cast<std::ptrdiff_t>(mid));
    const double floor = std::max(abs_floor, rel * zs[mid]);
    mo.ldf_tie_floor_levels.emplace_back(level, floor);
    if (floor > abs_floor) {
      if (n_raised < kMaxLevelsListed) {
        listed += std::format(
            "{}{:g} kV: {:.3e}", listed.empty() ? "" : ", ", level, floor);
      }
      ++n_raised;
    }
  }
  SPDLOG_INFO(
      "  LinDistFlow tie floor per voltage level (ldf_tie_floor=level; = {:g} "
      "× level median |Z|/V²; absolute floor {:.0e}) raised on {} of {} "
      "level(s){}{}{}",
      rel,
      abs_floor,
      n_raised,
      mo.ldf_tie_floor_levels.size(),
      n_raised > 0 ? ": " : "",
      listed,
      n_raised > kMaxLevelsListed ? ", …" : "");
}

void PlanningLP::report_ldf_ties(const Planning& planning)
{
  const LdfLineClassifier ldf {planning};
  if (!ldf.active()) {
    return;
  }
  const auto& opts = ldf.options();
  std::size_t lines = 0;
  std::size_t ties = 0;
  std::size_t unknown = 0;
  double z_min = std::numeric_limits<double>::infinity();
  double z_max = 0.0;
  for (const auto& line : planning.system.line_array) {
    const Bus* b = ldf.branch_bus_b(line);
    if (b == nullptr) {
      continue;
    }
    ++lines;
    bool known = true;
    if (ldf.tie(line, &known)) {
      ++ties;
      continue;
    }
    std::optional<double> r;
    std::optional<double> x;
    std::optional<double> v;
    if (!known || !static_stage_value(line.resistance, r)
        || !static_stage_value(line.reactance, x)
        || !static_stage_value(line.voltage, v))
    {
      ++unknown;
      continue;
    }
    const double vkv = opts.ldf_class_voltage(v, b->voltage.value_or(1.0));
    const double v2 = vkv > 0.0 ? vkv * vkv : 1.0;
    const double z = std::hypot(r.value_or(0.0), x.value_or(0.0)) / v2;
    z_min = std::min(z_min, z);
    z_max = std::max(z_max, z);
  }
  if (lines == 0) {
    return;
  }
  const bool tie_mode = opts.tiny_reactance_mode() == TinyReactanceMode::tie;
  SPDLOG_INFO(
      "  LinDistFlow zero-impedance ties (tiny_reactance_mode={}): {} of {} "
      "LinDistFlow line(s) collapsed to w_a/t² = w_b (|R|/V² and |X|/V² "
      "below the {} floor, absolute {:.1e} p.u.); the other {} span "
      "|Z|/V² = [{:.3e}, {:.3e}] p.u.{}",
      tie_mode ? "tie" : "dc",
      ties,
      lines,
      opts.ldf_tie_floor() == LdfTieFloor::level ? "per-level" : "absolute",
      opts.dc_line_reactance_threshold(),
      lines - ties - unknown,
      z_min <= z_max ? z_min : 0.0,
      z_max,
      unknown > 0 ? std::format(" ({} line(s) with file-backed R / X / V not "
                                "classified here)",
                                unknown)
                  : std::string {});
}

// ── Line reactance validation ────────────────────────────────────────────

std::optional<double> PlanningLP::median_line_reactance_pu(
    const Planning& planning)
{
  std::vector<double> xs;
  xs.reserve(planning.system.line_array.size());
  // θ lines only: a LinDistFlow branch has no KVL row (and its X may be
  // in Ω at the bus voltage while `line_reactance_pu` reads V = 1).
  const LdfLineClassifier ldf {planning};
  for (const auto& line : planning.system.line_array) {
    if (ldf.branch(line)) {
      continue;
    }
    if (const auto pu = line_reactance_pu(line)) {
      xs.push_back(*pu);
    }
  }
  if (xs.empty()) {
    return std::nullopt;
  }
  const auto mid = xs.size() / 2;
  std::ranges::nth_element(xs, xs.begin() + static_cast<std::ptrdiff_t>(mid));
  return xs[mid];
}

double PlanningLP::effective_tiny_reactance_threshold(const Planning& planning)
{
  const auto& mo = planning.options.model_options;
  const double abs_floor = mo.dc_line_reactance_threshold.value_or(
      PlanningOptionsLP::default_dc_line_reactance_threshold);
  const double rel = mo.tiny_reactance_rel_threshold.value_or(
      PlanningOptionsLP::default_tiny_reactance_rel_threshold);
  if (!(rel > 0.0) || !tiny_reactance_level_floors(planning).empty()) {
    return abs_floor;  // none, or one floor per voltage level
  }
  const auto median = median_line_reactance_pu(planning);
  if (!median.has_value()) {
    return abs_floor;
  }
  return std::max(abs_floor, rel * *median);
}

std::vector<std::pair<double, double>> PlanningLP::tiny_reactance_level_floors(
    const Planning& planning)
{
  std::vector<std::pair<double, double>> floors;
  const auto& mo = planning.options.model_options;
  const double rel = mo.tiny_reactance_rel_threshold.value_or(
      PlanningOptionsLP::default_tiny_reactance_rel_threshold);
  if (!(rel > 0.0) || !tiny_reactance_per_level(planning)) {
    return floors;
  }
  const double abs_floor = mo.dc_line_reactance_threshold.value_or(
      PlanningOptionsLP::default_dc_line_reactance_threshold);
  std::map<double, std::vector<double>> by_level;
  const LdfLineClassifier ldf {planning};  // θ lines only
  for (const auto& line : planning.system.line_array) {
    if (ldf.branch(line)) {
      continue;
    }
    // line_reactance_pu has a value only when the voltage has one.
    const auto pu = line_reactance_pu(line);
    const auto v = line_repr_voltage(line);
    if (!pu.has_value() || !v.has_value()) {
      continue;
    }
    by_level[tie_floor_level_key(*v)].push_back(*pu);
  }
  if (by_level.size() <= 1) {
    return floors;  // one level: the global rule is the same floor
  }
  floors.reserve(by_level.size());
  for (auto& [level, xs] : by_level) {
    const auto mid = xs.size() / 2;
    std::ranges::nth_element(xs, xs.begin() + static_cast<std::ptrdiff_t>(mid));
    floors.emplace_back(level, std::max(abs_floor, rel * xs[mid]));
  }
  return floors;
}

double PlanningLP::tiny_reactance_floor(const Planning& planning,
                                        const Line& line)
{
  const auto& mo = planning.options.model_options;
  const double fallback = mo.dc_line_reactance_threshold.value_or(
      PlanningOptionsLP::default_dc_line_reactance_threshold);
  const auto v = line_repr_voltage(line);
  return v.has_value() ? tie_floor_at(mo.tie_floor_levels, *v, fallback)
                       : fallback;
}

void PlanningLP::validate_line_reactance(Planning& planning)
{
  // The Kirchhoff row coefficient is x_τ = τ · X / V² (per-unit
  // susceptance), so the dimensionally-correct outlier check is
  // |X/V²| < threshold rather than |X| < threshold (the previous
  // hardcoded 1e-4 raw-X check missed V-vs-kV unit-typo lines on
  // physical-unit inputs and was over-aggressive on per-unit inputs).
  //
  // Lines with `X = 0` or a per-unit reactance below the threshold are
  // near-zero-impedance branches (bus-bar segments, couplers,
  // series-compensation auxiliary nodes, very-low-X transformers) or
  // data-entry mistakes (V entered in V instead of kV).  Their `x_τ`
  // coefficient is zero or numerically negligible, so it must not reach
  // the Kirchhoff matrix.  `model_options.tiny_reactance_mode` selects
  // what replaces it:
  //
  //   * `tie` (default): keep the value; the KVL assemblers classify the
  //     line as a zero-impedance tie (`PlanningOptionsLP::
  //     classify_line_reactance`) and emit `−θ_a + θ_b = −φ` without the
  //     flow term — the physical limit X → 0, forcing the two bus angles
  //     equal.  A tie between two buses whose `reference_theta` pins are
  //     inconsistent would make the LP infeasible: that line falls back
  //     to a DC link (reactance unset) with a warning.
  //   * `dc` (legacy): rewrite sub-threshold reactances to 0; `X = 0`
  //     lines are DC links (no KVL coupling), which lets the LP use them
  //     as free phase shifters.
  //
  // Only lines with NO reactance (HVDC, PLP DC lines) are DC links in
  // `tie` mode.
  //
  // An EXACT zero (scalar `0`, or an inline schedule of zeros) is a
  // DECLARED tie — converters write bus couplers / auxiliary-bus links
  // this way on purpose — and is reported in one info line.  A nonzero
  // reactance below the threshold is ambiguous data (a coupler written
  // with a token impedance, or a unit error) and keeps one warning per
  // line.
  //
  // Default threshold is `default_dc_line_reactance_threshold` (1e-6
  // p.u.).  Real transmission `x_pu ≥ 1e-3` (4 OOM above) and real
  // distribution `x_pu ≥ 1e-4` (2 OOM above) so genuine lines are
  // never falsely flagged.  `model_options.dc_line_reactance_threshold
  // = 0` disables the sub-threshold test (exact zeros are still ties).
  //
  // Read the options directly from `model_options` — this pass runs
  // before `PlanningOptionsLP` is constructed (so before flat-to-model
  // migration), but both options are only exposed via `model_options`
  // and have no deprecated flat field, so direct lookup is safe.
  //
  // The floor is `max(dc_line_reactance_threshold,
  // tiny_reactance_rel_threshold × median |X/V²|)`, the median taken per
  // line voltage level (`tiny_reactance_rel_scope = voltage_level`,
  // default: stored in `model_options.tie_floor_levels`, which
  // `PlanningOptionsLP::classify_line_reactance` reads) or over every
  // line (`global`, legacy: `effective_tiny_reactance_threshold`; when
  // the relative term raises it, the effective value is written back
  // into `model_options.dc_line_reactance_threshold`).  Either way the
  // KVL assemblers, island detection, the AC check and
  // `auto_scale_theta` all classify against the same floors.
  auto& mo = planning.options.model_options;
  const double abs_floor = mo.dc_line_reactance_threshold.value_or(
      PlanningOptionsLP::default_dc_line_reactance_threshold);
  const double rel = mo.tiny_reactance_rel_threshold.value_or(
      PlanningOptionsLP::default_tiny_reactance_rel_threshold);
  mo.tie_floor_levels = tiny_reactance_level_floors(planning);
  if (!mo.tie_floor_levels.empty()) {
    constexpr std::size_t kMaxLevelsListed = 8;
    std::string raised;
    std::size_t n_raised = 0;
    for (const auto& [level, floor] : mo.tie_floor_levels) {
      if (!(floor > abs_floor)) {
        continue;
      }
      if (n_raised < kMaxLevelsListed) {
        raised += std::format(
            "{}{:g} kV: {:.3e}", raised.empty() ? "" : ", ", level, floor);
      }
      ++n_raised;
    }
    if (n_raised > 0) {
      SPDLOG_INFO(
          "  Line reactance validation: zero-impedance floor per voltage "
          "level (= {:g} × level median |X/V²|; absolute floor {:.0e}) "
          "raised on {} of {} level(s): {}{}.",
          rel,
          abs_floor,
          n_raised,
          mo.tie_floor_levels.size(),
          raised,
          n_raised > kMaxLevelsListed ? ", …" : "");
    }
  } else if (const double global_floor =
                 effective_tiny_reactance_threshold(planning);
             global_floor > abs_floor)
  {
    SPDLOG_INFO(
        "  Line reactance validation: zero-impedance floor |X/V²| < {:.3e} "
        "(= {:g} × median {:.3e}; absolute floor {:.0e}).",
        global_floor,
        rel,
        median_line_reactance_pu(planning).value_or(0.0),
        abs_floor);
    mo.dc_line_reactance_threshold = global_floor;
  }
  const auto floor_of = [&planning](const Line& line)
  { return tiny_reactance_floor(planning, line); };
  const auto mode =
      mo.tiny_reactance_mode
          .and_then([](const auto& name)
                    { return enum_from_name<TinyReactanceMode>(name); })
          .value_or(PlanningOptionsLP::default_tiny_reactance_mode);

  if (mode == TinyReactanceMode::dc) {
    const std::size_t clamped = clamp_line_pu_schedule_below(
        planning,
        floor_of,
        &Line::reactance,
        "reactance",
        "tiny_reactance_mode=dc: line treated as DC/HVDC, no Kirchhoff "
        "constraint");
    if (clamped > 0) {
      SPDLOG_INFO(
          "  Line reactance validation: clamped {} line(s) with "
          "|x_pu|=|X/V²| below the zero-impedance floor to zero "
          "(tiny_reactance_mode=dc).",
          clamped);
    }
    return;
  }

  // ── tiny_reactance_mode = tie ──
  std::unordered_map<Uid, const Bus*> bus_by_uid;
  std::unordered_map<std::string_view, const Bus*> bus_by_name;
  for (const auto& bus : planning.system.bus_array) {
    bus_by_uid.emplace(bus.uid, &bus);
    if (!bus.name.empty()) {
      bus_by_name.emplace(bus.name, &bus);
    }
  }
  const auto find_bus = [&](const SingleId& sid) -> const Bus*
  {
    if (const auto* uid = std::get_if<Uid>(&sid)) {
      const auto it = bus_by_uid.find(*uid);
      return it != bus_by_uid.end() ? it->second : nullptr;
    }
    const auto it = bus_by_name.find(std::get<Name>(sid));
    return it != bus_by_name.end() ? it->second : nullptr;
  };
  const auto bus_label = [](const Bus* bus, const SingleId& sid)
  {
    if (bus != nullptr) {
      return bus->name.empty() ? std::format("uid={}", bus->uid) : bus->name;
    }
    return std::visit([](const auto& v) { return std::format("{}", v); }, sid);
  };

  // One warning per UNDECLARED tie line (nonzero sub-threshold
  // reactance: ambiguous data); past `kMaxTieWarnings` the rest are
  // aggregated into a single summary line.  Declared ties (`X = 0`
  // exactly, see `is_declared_tie`) are intentional and only counted in
  // one info line naming the first few.
  constexpr std::size_t kMaxTieWarnings = 20;
  constexpr std::size_t kMaxDeclaredNames = 10;
  std::size_t ties = 0;
  std::size_t warned_ties = 0;
  std::size_t declared_ties = 0;
  std::string declared_names;
  std::size_t dc_fallbacks = 0;
  std::size_t lossless_ties = 0;
  const bool tie_losses =
      mo.tie_line_losses.value_or(PlanningOptionsLP::default_tie_line_losses);
  // A LinDistFlow branch has no KVL row: its tie is decided (and made
  // lossless) by the LinDistFlow rule on |R|/V² and |X|/V² at the bus
  // voltage (`PlanningOptionsLP::ldf_tie`, `LineLP::ldf_tie`).
  const LdfLineClassifier ldf {planning};
  for (auto& line : planning.system.line_array) {
    if (ldf.branch(line)) {
      continue;
    }
    const double threshold = floor_of(line);
    const auto pu = tie_reactance_pu(line, threshold);
    if (!pu.has_value()) {
      continue;
    }
    const Bus* bus_a = find_bus(line.bus_a);
    const Bus* bus_b = find_bus(line.bus_b);
    if (tie_conflicts_with_reference_theta(line, bus_a, bus_b)) {
      SPDLOG_WARN(
          "(line_reactance) Line '{}' (uid={}): zero-impedance tie between "
          "buses '{}' and '{}' whose reference_theta pins differ — line "
          "falls back to DC (reactance dropped, no Kirchhoff constraint).",
          line.name,
          line.uid,
          bus_label(bus_a, line.bus_a),
          bus_label(bus_b, line.bus_b));
      line.reactance.reset();
      ++dc_fallbacks;
      continue;
    }
    // A tie's resistance is as degenerate as its reactance: drop the
    // loss model (no loss column / segment / link row with `R/V²`-sized
    // coefficients) unless `tie_line_losses = true` keeps it.
    if (!tie_losses
        && (line.resistance.has_value() || line.lossfactor.has_value()))
    {
      line.resistance.reset();
      line.lossfactor.reset();
      ++lossless_ties;
    }
    ++ties;
    if (is_declared_tie(line)) {
      if (declared_ties < kMaxDeclaredNames) {
        declared_names += std::format(
            "{}'{}'", declared_names.empty() ? "" : ", ", line.name);
      }
      ++declared_ties;
      continue;
    }
    if (warned_ties < kMaxTieWarnings) {
      SPDLOG_WARN(
          "(line_reactance) Line '{}' (uid={}): |X/V²|={:.3e} "
          "(zero or below {:.1e}) — zero-impedance tie, angles of buses "
          "'{}' and '{}' forced equal.",
          line.name,
          line.uid,
          *pu,
          threshold,
          bus_label(bus_a, line.bus_a),
          bus_label(bus_b, line.bus_b));
    }
    ++warned_ties;
  }
  if (warned_ties > kMaxTieWarnings) {
    SPDLOG_WARN(
        "(line_reactance) … and {} more zero-impedance tie line(s) "
        "(bus angles forced equal).",
        warned_ties - kMaxTieWarnings);
  }
  if (declared_ties > 0) {
    SPDLOG_INFO(
        "  Line reactance validation: {} declared zero-impedance tie(s) "
        "(reactance = 0, bus angles equal): {}{}",
        declared_ties,
        declared_names,
        declared_ties > kMaxDeclaredNames ? ", …" : "");
  }
  if (ties > 0 || dc_fallbacks > 0) {
    SPDLOG_INFO(
        "  Line reactance validation (tiny_reactance_mode=tie): {} "
        "zero-impedance tie(s), {} DC fallback(s) on conflicting "
        "reference_theta, {} tie(s) made lossless "
        "(tie_line_losses=false).  Use tiny_reactance_mode=dc for the "
        "legacy free-flow DC treatment.",
        ties,
        dc_fallbacks,
        lossless_ties);
  }
}

// ── Line resistance validation ────────────────────────────────────────────

void PlanningLP::validate_line_resistance(Planning& planning)
{
  // The line loss-link row coefficient is `∝ 1/(R/V²)`, so a very-low-R line
  // injects a huge coefficient (the matrix max — e.g. 64102 for an `R/V²` of
  // 5e-8) for a physically negligible loss.  The dimensionally-correct outlier
  // check is therefore `|R/V²| < threshold`, mirroring
  // `validate_line_reactance` on `|X/V²|`.  Lines below the threshold are
  // almost always one of:
  //   1. data-entry mistakes (V in V instead of kV → R/V² 1e6× too small),
  //   2. transformers / busbar segments whose copper loss is below solver
  //      tolerance anyway, or
  //   3. lossless connectors (R = 0 sentinel).
  // In every case the right action is to drop the line out of the loss model.
  // We do this by rewriting the line's resistance schedule to scalar 0.0 — the
  // loss assembler in `line_losses` then takes its `R ≤ 0 → lossless` path and
  // omits the loss-PWL entirely (both the loss-pricing AND the
  // `line_loss*_link` rows), removing the outlier coefficients that blow up
  // `--no-scale` kappa.  Note: unlike the reactance floor (which the solver's
  // Ruiz equilibration can partially absorb under scaling), this matters most
  // on the unscaled path where no equilibration runs.
  //
  // Default threshold is `default_dc_line_resistance_threshold` (1e-7 p.u.).
  // Read directly from `model_options` — this pass runs before
  // `PlanningOptionsLP` is constructed; the option has no deprecated flat
  // field, so the direct lookup is safe.
  const double threshold =
      planning.options.model_options.dc_line_resistance_threshold.value_or(
          PlanningOptionsLP::default_dc_line_resistance_threshold);
  if (!(threshold > 0.0)) {
    return;
  }

  const std::size_t clamped = clamp_line_pu_schedule_below(
      planning,
      [threshold](const Line& /*line*/) { return threshold; },
      &Line::resistance,
      "resistance",
      "line treated as lossless, loss model dropped");

  if (clamped > 0) {
    SPDLOG_INFO(
        "  Line resistance validation: clamped {} line(s) with |r_pu|=|R/V²| "
        "below {:.0e} to zero.",
        clamped,
        threshold);
  }
}

// ── Battery self-discharge default ─────────────────────────────────────────

std::size_t PlanningLP::log_battery_annual_standing_loss_default(
    const Planning& planning)
{
  const auto& batteries = planning.system.battery_array;
  const auto n_default = static_cast<std::size_t>(std::ranges::count_if(
      batteries,
      [](const Battery& b) { return !b.annual_standing_loss.has_value(); }));
  if (n_default == 0) {
    return 0;
  }
  const double loss =
      planning.options.model_options.battery_annual_standing_loss.value_or(
          PlanningOptionsLP::default_battery_annual_standing_loss);
  SPDLOG_INFO(
      "  Battery self-discharge: {} of {} battery(ies) without "
      "annual_standing_loss "
      "use the default {:.4g} p.u./year ({:.3g} %/month); set "
      "model_options.battery_annual_standing_loss=0 to disable.",
      n_default,
      batteries.size(),
      loss,
      loss / 12.0 * 100.0);
  return n_default;
}

void PlanningLP::check_line_losses_precedence(const Planning& planning)
{
  std::ignore = line_losses::check_precedence(planning.system.line_array,
                                              planning.options.model_options);
}

// ── Power bound validation ─────────────────────────────────────────────────

void PlanningLP::validate_power_bounds(Planning& planning)
{
  // Generator pmax/pmin carried in raw MW.  A nonzero bound below
  // `k_power_bound_threshold` (1e-4 MW) is degenerate noise — almost always a
  // rounding artefact of an input pipeline (e.g. a capacity that should be 0
  // but ended up at 1e-5).  Rewriting it to *exactly* 0.0 lets the LP-assembly
  // zero-column skip drop the dead generation column cleanly.  Unlike the X/R
  // per-unit thresholds there is no voltage to divide by and no knob — the
  // probe is the raw value and the threshold is fixed.
  const std::size_t clamped =
      clamp_tb_sched_below(planning.system.generator_array,
                           k_power_bound_threshold,
                           &Generator::pmax,
                           "Generator",
                           "pmax")
      + clamp_tb_sched_below(planning.system.generator_array,
                             k_power_bound_threshold,
                             &Generator::pmin,
                             "Generator",
                             "pmin");

  if (clamped > 0) {
    SPDLOG_INFO(
        "  Power bound validation: clamped {} generator bound(s) with "
        "|value| below {:.0e} MW to zero.",
        clamped,
        k_power_bound_threshold);
  }
}

// ── Line transmission validation ───────────────────────────────────────────

void PlanningLP::validate_line_transmission(Planning& planning)
{
  // Line tmax_ab/tmax_ba carried in raw MW.  Same rationale as
  // `validate_power_bounds`: a nonzero transfer limit below
  // `k_power_bound_threshold` (1e-4 MW) is rewritten to exactly 0.0 so the
  // LP-assembly zero-row/column skip eliminates the dead flow column/capacity
  // row cleanly.
  const std::size_t clamped = clamp_tb_sched_below(planning.system.line_array,
                                                   k_power_bound_threshold,
                                                   &Line::tmax_ab,
                                                   "Line",
                                                   "tmax_ab")
      + clamp_tb_sched_below(planning.system.line_array,
                             k_power_bound_threshold,
                             &Line::tmax_ba,
                             "Line",
                             "tmax_ba")
      + clamp_tb_sched_below(planning.system.line_array,
                             k_power_bound_threshold,
                             &Line::max_flow,
                             "Line",
                             "max_flow")
      + clamp_tb_sched_below(planning.system.line_array,
                             k_power_bound_threshold,
                             &Line::min_flow,
                             "Line",
                             "min_flow")
      + clamp_tb_sched_below(planning.system.line_array,
                             k_power_bound_threshold,
                             &Line::max_rating,
                             "Line",
                             "max_rating")
      + clamp_tb_sched_below(planning.system.line_array,
                             k_power_bound_threshold,
                             &Line::min_rating,
                             "Line",
                             "min_rating")
      + clamp_tb_sched_below(planning.system.line_array,
                             k_power_bound_threshold,
                             &Line::overload_max_rating,
                             "Line",
                             "overload_max_rating")
      + clamp_tb_sched_below(planning.system.line_array,
                             k_power_bound_threshold,
                             &Line::overload_min_rating,
                             "Line",
                             "overload_min_rating")
      + clamp_tb_sched_below(planning.system.line_array,
                             k_power_bound_threshold,
                             &Line::outage_max_rating,
                             "Line",
                             "outage_max_rating")
      + clamp_tb_sched_below(planning.system.line_array,
                             k_power_bound_threshold,
                             &Line::outage_min_rating,
                             "Line",
                             "outage_min_rating")
      + clamp_tb_sched_below(planning.system.line_array,
                             k_power_bound_threshold,
                             &Line::conductor_rating_ab,
                             "Line",
                             "conductor_rating_ab")
      + clamp_tb_sched_below(planning.system.line_array,
                             k_power_bound_threshold,
                             &Line::conductor_rating_ba,
                             "Line",
                             "conductor_rating_ba")
      + clamp_tb_sched_below(planning.system.line_array,
                             k_power_bound_threshold,
                             &Line::equipment_rating_ab,
                             "Line",
                             "equipment_rating_ab")
      + clamp_tb_sched_below(planning.system.line_array,
                             k_power_bound_threshold,
                             &Line::equipment_rating_ba,
                             "Line",
                             "equipment_rating_ba")
      + clamp_tb_sched_below(planning.system.line_array,
                             k_power_bound_threshold,
                             &Line::security_limit_ab,
                             "Line",
                             "security_limit_ab")
      + clamp_tb_sched_below(planning.system.line_array,
                             k_power_bound_threshold,
                             &Line::security_limit_ba,
                             "Line",
                             "security_limit_ba");

  if (clamped > 0) {
    SPDLOG_INFO(
        "  Line transmission validation: clamped {} line bound(s) with "
        "|value| below {:.0e} MW to zero.",
        clamped,
        k_power_bound_threshold);
  }
}

// ── Adaptive scale_theta computation ──────────────────────────────────────

void PlanningLP::resolve_candidate_kirchhoff_mode(Planning& planning)
{
  auto& mo = planning.options.model_options;
  const PlanningOptionsLP opts {planning.options};
  const auto& sys = planning.system;
  const bool with_candidates = opts.candidate_line_kvl_disjunctive();
  if (!opts.use_kirchhoff() || opts.use_single_bus()
      || (!with_candidates && sys.line_commitment_array.empty()))
  {
    return;
  }

  std::unordered_map<Uid, std::size_t> bus_by_uid;
  std::unordered_map<std::string, std::size_t> bus_by_name;
  for (std::size_t i = 0; i < sys.bus_array.size(); ++i) {
    bus_by_uid.emplace(sys.bus_array[i].uid, i);
    bus_by_name.emplace(sys.bus_array[i].name, i);
  }
  const auto bus_index = [&](const SingleId& id) -> std::optional<std::size_t>
  {
    if (const auto* uid = std::get_if<Uid>(&id)) {
      if (const auto it = bus_by_uid.find(*uid); it != bus_by_uid.end()) {
        return it->second;
      }
    } else if (const auto it = bus_by_name.find(std::get<Name>(id));
               it != bus_by_name.end())
    {
      return it->second;
    }
    return std::nullopt;
  };

  // Installed capacity > 0 in every stage (a schedule read from a file
  // is unknown here: not firm).
  const auto firm_capacity = [](const OptTRealFieldSched& cap)
  {
    if (!cap.has_value()) {
      return false;
    }
    if (const auto* v = std::get_if<double>(&*cap)) {
      return *v > 0.0;
    }
    if (const auto* vec = std::get_if<std::vector<double>>(&*cap)) {
      return !vec->empty()
          && std::ranges::all_of(*vec, [](double c) { return c > 0.0; });
    }
    return false;
  };
  const auto always_active = [](const OptActive& active)
  {
    if (!active.has_value()) {
      return true;
    }
    const auto* v = std::get_if<IntBool>(&*active);
    return v != nullptr && *v != 0;
  };

  // Ordered: the lines it holds are named, in this order, in the
  // fallback warning below (a hash set would order them by hash).
  std::set<std::size_t> switched;
  for (const auto& lc : sys.line_commitment_array) {
    for (std::size_t li = 0; li < sys.line_array.size(); ++li) {
      const auto& l = sys.line_array[li];
      const bool match = std::visit(
          [&](const auto& id)
          {
            if constexpr (std::is_same_v<std::decay_t<decltype(id)>, Uid>) {
              return l.uid == id;
            } else {
              return l.name == id;
            }
          },
          lc.line);
      if (match) {
        switched.insert(li);
      }
    }
  }

  std::vector<std::size_t> root(sys.bus_array.size());
  for (std::size_t i = 0; i < root.size(); ++i) {
    root[i] = i;
  }
  const auto find = [&root](std::size_t b)
  {
    while (root[b] != b) {
      root[b] = root[root[b]];
      b = root[b];
    }
    return b;
  };

  struct Ends
  {
    std::size_t li;
    std::size_t a;
    std::size_t b;
  };
  std::vector<Ends> candidates;
  std::vector<Ends> others;  // every non-candidate line with a voltage law
  for (std::size_t li = 0; li < sys.line_array.size(); ++li) {
    const auto& l = sys.line_array[li];
    if (!l.reactance.has_value()) {
      continue;  // DC link: no voltage law
    }
    const auto a = bus_index(l.bus_a);
    const auto b = bus_index(l.bus_b);
    if (!a || !b || *a == *b) {
      continue;
    }
    if (with_candidates && l.expcap.has_value() && !firm_capacity(l.capacity)) {
      candidates.push_back({.li = li, .a = *a, .b = *b});
      continue;
    }
    others.push_back({.li = li, .a = *a, .b = *b});
    if (always_active(l.active) && !l.in_service.has_value()
        && !switched.contains(li))
    {
      root[find(*a)] = find(*b);
    }
  }

  // Continuous candidates with the `fraction` indicator: a partly built
  // line relaxes its voltage law in proportion to the unbuilt fraction.
  // That matters only for a candidate inside a loop (its ends joined by
  // other lines, existing or candidate): warn once, naming them.
  if (with_candidates
      && opts.candidate_line_kvl_indicator() == CandidateKvlIndicator::fraction)
  {
    std::string loose;
    std::size_t n_loose = 0;
    std::vector<std::size_t> r2(sys.bus_array.size());
    for (const auto& c : candidates) {
      if (sys.line_array[c.li].integer_expmod.value_or(false)) {
        continue;
      }
      for (std::size_t i = 0; i < r2.size(); ++i) {
        r2[i] = i;
      }
      const auto f2 = [&r2](std::size_t b)
      {
        while (r2[b] != b) {
          r2[b] = r2[r2[b]];
          b = r2[b];
        }
        return b;
      };
      for (const auto& e : others) {
        r2[f2(e.a)] = f2(e.b);
      }
      for (const auto& e : candidates) {
        if (e.li != c.li) {
          r2[f2(e.a)] = f2(e.b);
        }
      }
      if (f2(c.a) == f2(c.b)) {
        if (n_loose < 5) {
          loose += std::format(
              "{}'{}'", loose.empty() ? "" : ", ", sys.line_array[c.li].name);
        }
        ++n_loose;
      }
    }
    if (n_loose > 0) {
      // WARN only when the user chose `fraction` explicitly; with the
      // indicator unset `fraction` is gtopt's own default, so the note is
      // informational (same text, INFO level).
      const auto level =
          opts.model_options().candidate_line_kvl_indicator.has_value()
          ? spdlog::level::warn
          : spdlog::level::info;
      GTOPT_LOG(
          level,
          "  candidate_line_kvl_disjunctive: {} continuous candidate line(s) "
          "in a loop ({}{}): with candidate_line_kvl_indicator=fraction a "
          "partly built line relaxes its voltage law (LP lower bound) — use "
          "integer_expmod or candidate_line_kvl_indicator=binary for an "
          "exact law",
          n_loose,
          loose,
          n_loose > 5 ? ", ..." : "");
    }
  }

  if (opts.kirchhoff_mode() != KirchhoffMode::cycle_basis) {
    return;
  }

  std::string names;
  std::size_t n_cut = 0;
  const auto add_name = [&](std::size_t li)
  {
    if (n_cut < 5) {
      names += std::format(
          "{}'{}'", names.empty() ? "" : ", ", sys.line_array[li].name);
    }
    ++n_cut;
  };
  for (const auto& c : candidates) {
    if (find(c.a) != find(c.b)) {
      add_name(c.li);
    }
  }

  // Switchable lines: the cycle row of an open line is relaxed, which is
  // exact only when the line lies in at most one fundamental cycle (then
  // the other cycles still span the loops of the network without it).
  // Build the static basis the way `add_kvl_rows` does — firm lines
  // first, switchable / candidate / scheduled lines last — and count.
  if (!switched.empty()) {
    std::vector<kirchhoff::cycle_basis::Edge> edges;
    std::vector<bool> deferred;
    for (std::size_t li = 0; li < sys.line_array.size(); ++li) {
      const auto& l = sys.line_array[li];
      if (!l.reactance.has_value()) {
        continue;
      }
      const auto a = bus_index(l.bus_a);
      const auto b = bus_index(l.bus_b);
      if (!a || !b || *a == *b) {
        continue;
      }
      edges.push_back({.line_index = li, .bus_a = *a, .bus_b = *b});
      deferred.push_back(switched.contains(li)
                         || (l.expcap.has_value() && !firm_capacity(l.capacity))
                         || !always_active(l.active)
                         || l.in_service.has_value());
    }
    std::unordered_map<std::size_t, std::size_t> n_cycles;
    for (const auto& cycle : kirchhoff::cycle_basis::build_fundamental_cycles(
             sys.bus_array.size(), edges, deferred))
    {
      for (const auto& ce : cycle) {
        if (switched.contains(ce.line_index)) {
          ++n_cycles[ce.line_index];
        }
      }
    }
    for (const auto li : switched) {
      if (const auto it = n_cycles.find(li);
          it != n_cycles.end() && it->second > 1)
      {
        add_name(li);
      }
    }
  }
  if (n_cut == 0) {
    return;
  }
  SPDLOG_WARN(
      "  {} candidate or switchable line(s) ({}{}) lie in more than one "
      "loop (no firm existing path closes one around them); "
      "kirchhoff_mode=cycle_basis cannot keep their loops exact — using "
      "kirchhoff_mode=node_angle",
      n_cut,
      names,
      n_cut > 5 ? ", ..." : "");
  mo.kirchhoff_mode = OptName {std::string {"node_angle"}};
}

namespace
{

/// Largest value of a (scalar / per-stage / per-stage-block) schedule;
/// nullopt for a file schedule (unknown before the LP is built).
template<typename Sched>
[[nodiscard]] std::optional<double> theta_sched_max(const Sched& sched)
{
  return std::visit(
      [](const auto& v) -> std::optional<double>
      {
        using V = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<V, double>) {
          return v;
        } else if constexpr (std::is_same_v<V, std::vector<double>>) {
          return v.empty() ? 0.0 : std::ranges::max(v);
        } else if constexpr (std::is_same_v<V,
                                            std::vector<std::vector<double>>>) {
          double m = 0.0;
          for (const auto& row : v) {
            for (const double x : row) {
              m = std::max(m, x);
            }
          }
          return m;
        } else {
          return std::nullopt;
        }
      },
      sched);
}

/// Per-uid largest |value| of the long-layout input tables that line
/// ratings name as file schedules (e.g. `tmax_ab = "tmax_ab"` reads
/// `<input>/Line/tmax_ab`).  Each table is read once, at the auto
/// `theta_max` step.  A table that cannot be read gives nullopt for every
/// uid: the line then counts as unrated, as before, with one warning.
class ThetaFileRatingCache
{
public:
  explicit ThetaFileRatingCache(const PlanningOptionsLP& opts) noexcept
      : m_opts_(&opts)
  {
  }

  [[nodiscard]] std::optional<double> max_abs(std::string_view owner_class,
                                              std::string_view fsched,
                                              Uid uid)
  {
    const auto ref = parse_file_sched_ref(owner_class, fsched);
    const Uid row_uid = ref.uid.value_or(uid);
    auto key = std::format("{}/{}", ref.class_name, ref.field_name);
    auto it = m_tables_.find(key);
    if (it == m_tables_.end()) {
      it = m_tables_.emplace(std::move(key), load(ref)).first;
    }
    if (!it->second) {
      return std::nullopt;
    }
    const auto v = it->second->find(row_uid);
    if (v == it->second->end()) {
      return std::nullopt;
    }
    return v->second;
  }

private:
  using UidMax = std::unordered_map<Uid, double>;

  [[nodiscard]] static std::optional<std::vector<double>> doubles(
      const ArrowChunkedArray& col)
  {
    if (!col) {
      return std::nullopt;
    }
#if GTOPT_USE_ARROW
    arrow::compute::CastOptions cast_opts;
    cast_opts.to_type = arrow::float64();
    auto cast = arrow::compute::Cast(col, cast_opts);
    if (!cast.ok()) {
      return std::nullopt;
    }
    const auto chunked = cast->chunked_array();
#else
    auto casted = cast_chunked(col, ColumnType::float64);
    if (!casted) {
      return std::nullopt;
    }
    const auto& chunked = *casted;
#endif
    std::vector<double> out;
    out.reserve(static_cast<std::size_t>(chunked->length()));
    for (const auto& chunk : chunked->chunks()) {
#if GTOPT_USE_ARROW
      const arrow::DoubleArray arr(chunk->data());  // float64 after the cast
      for (int64_t i = 0; i < arr.length(); ++i) {
        out.push_back(arr.IsNull(i) ? std::nan("") : arr.Value(i));
      }
#else
      const auto& arr = column_as<DoubleArray>(*chunk);
      for (std::int64_t i = 0; i < arr.length(); ++i) {
        out.push_back(arr.is_null(i) ? std::nan("") : arr.value(i));
      }
#endif
    }
    return out;
  }

  [[nodiscard]] std::optional<UidMax> load(const FileSchedRef& ref) const
  {
    if (unsafe_table_ref(ref.class_name, ref.field_name)) {
      return std::nullopt;  // refused by the schedule reader as well
    }
    const auto path = build_table_path(
        m_opts_->input_directory(), ref.class_name, ref.field_name);
    const auto table =
        try_read_table(path,
                       m_opts_->input_format(),
                       m_opts_->resource_limits().input_file_cap(),
                       m_opts_->input_options());
    if (!table) {
      SPDLOG_WARN(
          "  Auto theta_max: line rating table {}/{} not read ({}): its "
          "lines count as unrated",
          ref.class_name,
          ref.field_name,
          table.error());
      return std::nullopt;
    }
    const auto& tab = *table;
    if (!is_long_layout(tab)) {
      SPDLOG_WARN(
          "  Auto theta_max: line rating table {}/{} is not in long layout: "
          "its lines count as unrated",
          ref.class_name,
          ref.field_name);
      return std::nullopt;
    }
#if GTOPT_USE_ARROW
    const auto uids = doubles(tab->GetColumnByName("uid"));
    const auto values = doubles(tab->GetColumnByName("value"));
#else
    const auto uids = doubles(tab->get_column("uid"));
    const auto values = doubles(tab->get_column("value"));
#endif
    if (!uids || !values || uids->size() != values->size()) {
      return std::nullopt;
    }
    UidMax out;
    for (std::size_t i = 0; i < uids->size(); ++i) {
      const double u = (*uids)[i];
      const double v = (*values)[i];
      if (!std::isfinite(u) || u != std::trunc(u) || !std::isfinite(v)) {
        continue;
      }
      auto& m = out[static_cast<Uid>(u)];
      m = std::max(m, std::abs(v));
    }
    return out;
  }

  const PlanningOptionsLP* m_opts_;
  std::unordered_map<std::string, std::optional<UidMax>> m_tables_ {};
};

/// The physical flow range [MW] of an unrated line from the planning
/// data (`line_losses::physical_loss_range` of Σ_g max pmax (else
/// capacity) and Σ_d max lmax, the latter ≥ the peak demand): an upper
/// bound of the LP-time range of the loss model.  0 when a value needed
/// is a file schedule (unknown here).
[[nodiscard]] double theta_physical_range(const System& system)
{
  double gen_mw = 0.0;
  bool gen_unbounded = false;
  for (const auto& g : system.generator_array) {
    std::optional<double> v;
    if (g.pmax.has_value()) {
      v = theta_sched_max(*g.pmax);
    } else if (g.capacity.has_value()) {
      v = theta_sched_max(*g.capacity);
    } else {
      gen_unbounded = true;  // no limit given: no generation side
      continue;
    }
    if (!v) {
      return 0.0;
    }
    gen_mw += std::isfinite(*v) ? std::max(*v, 0.0) : 0.0;
  }
  double demand_mw = 0.0;
  for (const auto& d : system.demand_array) {
    if (!d.lmax.has_value()) {
      continue;
    }
    const auto v = theta_sched_max(*d.lmax);
    if (!v) {
      return 0.0;
    }
    demand_mw += std::isfinite(*v) ? std::max(*v, 0.0) : 0.0;
  }
  return line_losses::physical_loss_range(gen_unbounded ? 0.0 : gen_mw,
                                          demand_mw);
}

}  // namespace

void PlanningLP::auto_scale_theta(Planning& planning)
{
  // `scale_theta` ENLARGES the angle: θ_LP = scale_theta · θ (rad), so
  // `1` = radians and `1000` = milliradians.  (Between 2026-03 and 2026-11
  // the meaning was inverted, θ = θ_LP · scale_theta, with auto values
  // ~1e-4; old JSONs carrying such values now shrink θ — warn.)
  //
  // Computes, independently:
  //   * `scale_theta = 1 / (k_theta_auto_divisor · median(x_τ))` — only
  //     when not set by the user;
  //   * `theta_max = Σ_l tmax_l · x_τ_l` — only when not set by the user,
  //     but REGARDLESS of `scale_theta` (plp2gtopt pins `scale_theta = 1`
  //     in node_angle mode; skipping theta_max then silently left the
  //     angle columns at ±2π and capped flows below tmax);
  //   * the x_τ spread (unit-consistency) validation — always.
  auto& opts = planning.options;
  {
    const auto& mo0 = opts.model_options;
    const bool kirchhoff_on =
        mo0.use_kirchhoff.value_or(PlanningOptionsLP::default_use_kirchhoff)
        && !mo0.use_single_bus.value_or(
            PlanningOptionsLP::default_use_single_bus);
    if (kirchhoff_on && mo0.scale_theta.has_value() && *mo0.scale_theta < 1.0) {
      SPDLOG_WARN(
          "  model_options.scale_theta = {:.6g} < 1 shrinks the bus angle "
          "(θ_LP = scale_theta · θ).  The meaning changed in 2026-11: it "
          "used to be θ = θ_LP · scale_theta.  For the old value use "
          "{:.6g}, or leave scale_theta unset for auto (1/(3·median X/V²)).{}",
          *mo0.scale_theta,
          *mo0.scale_theta > 0.0 ? 1.0 / *mo0.scale_theta : 1.0,
          *mo0.scale_theta > 0.0 ? "" : "  Non-positive value: ignored (1).");
    }
  }
  // Global `auto_scale = false` kill switch (`--no-scale`): skip every
  // auto-scale heuristic so LP coefficients stay in raw physical units.
  // The angle bound `theta_max` is not a scale but a feasibility bound:
  // it is still derived (unless set), so node_angle never caps a line
  // flow below tmax with the ±2π default.
  const bool no_auto_scale = !opts.model_options.auto_scale.value_or(
      PlanningOptionsLP::default_auto_scale);
  // Post-§11 (2026-05-17): the legacy top-level mirrors on
  // `PlanningOptions` were removed.  Single source is
  // `opts.model_options.*`.
  const auto& mo = opts.model_options;
  const bool auto_scale_theta_value =
      !no_auto_scale && !mo.scale_theta.has_value();
  const bool auto_theta_max = !mo.theta_max.has_value();
  if (no_auto_scale && !auto_theta_max) {
    return;
  }

  // Don't auto-scale when Kirchhoff is disabled or single-bus mode.
  if (mo.use_kirchhoff.has_value() && !*mo.use_kirchhoff) {
    return;
  }
  if (mo.use_single_bus.has_value() && *mo.use_single_bus) {
    return;
  }

  // Collect scalar x_tau = X / V² values from all lines.
  //
  // The node_angle KVL row is written in its natural form
  //   −θ_a + θ_b + x_τ·f_p − x_τ·f_n = −φ
  // (kirchhoff_node_angle.cpp).  With θ_LP = scale_theta · θ the θ_LP
  // coefficient becomes ±1/scale_theta (flatten applies the Bus.theta
  // VariableScale = 1/scale_theta).  To give it the magnitude of the flow
  // terms of the median line — so row-max equilibration produces a
  // near-identity Kirchhoff row — 1/scale_theta = median(|x_τ|) would do;
  // the auto rule further divides scale_theta by k_theta_auto_divisor (see
  // below), i.e. scale_theta = 1 / (3 · median(X/V²)).  The cycle_basis
  // assembler multiplies its rows by the same scale_theta.
  //
  // Collecting median(X) directly (the previous heuristic) is wrong because
  // it is computed in a space orthogonal to the true susceptance spread on
  // a mixed-voltage network: high-voltage lines (500 kV) have tiny x_tau
  // but arbitrary raw X, and the median picks the raw-X middle, not the
  // x_tau middle, yielding assembled coefficients ~1e7 instead of ~1.
  const auto sched_to_scalar = [](const auto& sched) -> double
  {
    if (std::holds_alternative<double>(sched)) {
      return std::get<double>(sched);
    }
    if (std::holds_alternative<std::vector<double>>(sched)) {
      const auto& vec = std::get<std::vector<double>>(sched);
      if (!vec.empty()) {
        return vec.front();
      }
    }
    return 0.0;
  };

  // Extract a representative scalar from a (per-stage, per-block)
  // tmax schedule.  Picks the maximum across all entries so the
  // resulting `theta_max` covers the worst-case line capacity
  // realisation (capacity-expansion bumps, peak-stage tmax, etc.).
  // Line ratings given as file schedules are read here (max |value| over
  // the table rows of the line): before internal #1040 they counted as
  // unrated and added the per-line ceiling to theta_max (6005 rad on the
  // CEN PO2026 10-year case instead of 6.28).
  const PlanningOptionsLP theta_opts_lp {planning.options};
  ThetaFileRatingCache theta_file_ratings {theta_opts_lp};
  Uid theta_line_uid {};
  const auto tb_sched_to_max = [&](const auto& sched) -> double
  {
    if (const auto* fs = std::get_if<FileSched>(&sched)) {
      return theta_file_ratings.max_abs("Line", *fs, theta_line_uid)
          .value_or(0.0);
    }
    if (std::holds_alternative<double>(sched)) {
      return std::get<double>(sched);
    }
    if (std::holds_alternative<std::vector<std::vector<double>>>(sched)) {
      double m = 0.0;
      for (const auto& row : std::get<std::vector<std::vector<double>>>(sched))
      {
        for (const auto v : row) {
          m = std::max(m, v);
        }
      }
      return m;
    }
    return 0.0;
  };

  std::vector<double> x_taus;
  // Cumulative `Σ_l (tmax_l · x_τ_l)` — used as the topology-aware
  // upper bound on `|θ_a − θ_b|` along any path.  See the `theta_max`
  // assignment below for the rationale.
  //
  // Per-line contribution `tmax_l · x_τ_l` is clamped at
  // ``kPerLineThetaContrib`` so a single "no hard cap" sentinel
  // (``tmax_ab >= 1e5`` emitted by converters when a line has no
  // explicit transmission limit) cannot inflate the global
  // ``theta_max`` into the 10^5+ range and destabilise the LP's
  // angle-column bounds (CPLEX/IPM numerics degrade once
  // ``|θ| ≫ 10^3``).  The clamp is generous (`1e3` rad ≈ 160 full
  // rotations) so real fixtures, where per-line contributions are
  // O(10-100) rad, are unaffected.
  constexpr double kPerLineThetaContrib = 1e3;
  double theta_max_accum = 0.0;
  std::vector<double> unrated_x_taus;  ///< x_τ of the lines with no tmax
  // Per-unit floor below which a nonzero line is a zero-impedance tie
  // (`tiny_reactance_mode = tie`, see `validate_line_reactance`); 0
  // disables the exclusion.
  const double tie_threshold =
      mo.tiny_reactance_mode
              .and_then([](const auto& name)
                        { return enum_from_name<TinyReactanceMode>(name); })
              .value_or(PlanningOptionsLP::default_tiny_reactance_mode)
          == TinyReactanceMode::tie
      ? mo.dc_line_reactance_threshold.value_or(
            PlanningOptionsLP::default_dc_line_reactance_threshold)
      : 0.0;
  std::size_t clamped_lines = 0;
  // Unit-consistency diagnostics (P0-3 below), gathered in the same
  // O(lines) pass: the lines holding the extreme x_τ, and how many lines
  // carry a per-unit-like voltage (unset or V <= 2; unset is on the
  // system base under `line_impedance_units = "pu"`) or a physical one
  // (V >= 10 kV), with one example line of each class.
  struct XTauLineRef
  {
    const Line* line {nullptr};
    double x_tau {0.0};
    double x {0.0};
    double v {1.0};
    bool v_set {false};
  };
  constexpr double kPerUnitVoltageMax = 2.0;
  constexpr double kPhysicalVoltageMin = 10.0;
  XTauLineRef min_ref;
  XTauLineRef max_ref;
  XTauLineRef pu_example;
  XTauLineRef phys_example;
  std::size_t pu_like_lines = 0;
  std::size_t physical_lines = 0;
  std::size_t sys_base_lines = 0;
  // Impedance base [MVA] of a line without voltage (internal #968):
  // the system base when `line_impedance_units = "pu"` is declared, else
  // 1 (V = 1, the historical convention).
  const bool pu_on_system_base =
      mo.line_impedance_units.and_then(
          [](const auto& name)
          { return enum_from_name<LineImpedanceUnits>(name); })
      == LineImpedanceUnits::pu;
  const double sys_base = mo.ac_check_base_mva.value_or(
                              DefaultRef<Real> {"model", "ac-check-base-mva"})
          > 0.0
      ? mo.ac_check_base_mva.value_or(
            DefaultRef<Real> {"model", "ac-check-base-mva"})
      : 100.0;
  const double pu_base = pu_on_system_base ? sys_base : 1.0;
  // LinDistFlow branches (every line under the plain LinDistFlow model,
  // the lines touching the LinDistFlow zone under the mixed one) have no
  // θ / KVL row: their X/V² must not set scale_theta, theta_max or the
  // x_tau spread.
  const LdfLineClassifier ldf {planning};
  for (const auto& line : planning.system.line_array) {
    if (!line.reactance.has_value()) {
      continue;
    }
    // Magnitude: a series-compensated line (x < 0) turns the angle by
    // |x_τ|·f, so it counts in theta_max (the θ bounds and the
    // global_theta big-M) and in the median like any other line.
    const double x = std::abs(sched_to_scalar(*line.reactance));
    if (x == 0.0) {
      continue;
    }
    if (ldf.branch(line)) {
      continue;
    }
    // Voltage defaults to 1.0 (per-unit mode) when omitted — matches the
    // convention in line_lp.cpp:62 and include/gtopt/line.hpp:63-65.
    double v = 1.0;
    bool v_set = false;
    if (line.voltage.has_value()) {
      const double vs = sched_to_scalar(*line.voltage);
      if (vs > 0.0) {
        v = vs;
        v_set = true;
      }
    }
    // Zero-impedance ties (`tiny_reactance_mode = tie`) carry no flow
    // coefficient in the KVL rows, so their tiny x_τ must not pull the
    // median / spread statistics.  (`dc` mode already clamped them.)
    // The classification reads X with V = 1 on a per-unit line.
    if (tie_threshold > 0.0
        && x / (v * v) < tie_floor_at(mo.tie_floor_levels, v, tie_threshold))
    {
      continue;
    }
    // x_τ as the KVL rows stamp it: X / V², with V² the impedance base
    // of a line without voltage: S_base under `line_impedance_units =
    // "pu"`, else 1 (`PlanningOptionsLP::line_pu_base_mva`, #968)
    const double x_tau = x / (line.voltage.has_value() ? v * v : pu_base);
    if (x_tau > 0.0) {
      x_taus.push_back(x_tau);
      const XTauLineRef ref {
          .line = &line,
          .x_tau = x_tau,
          .x = x,
          .v = v,
          .v_set = v_set,
      };
      if (min_ref.line == nullptr || x_tau < min_ref.x_tau) {
        min_ref = ref;
      }
      if (max_ref.line == nullptr || x_tau > max_ref.x_tau) {
        max_ref = ref;
      }
      // Voltage classes.  Under `line_impedance_units = "pu"` a line
      // without voltage is per-unit on the system base (x_τ = X/S_base,
      // internal #968), consistent with kV/Ω lines.  Otherwise it is
      // stamped with V = 1 (a 1 MVA base) and is per-unit-like, as an
      // explicit V <= 2.  A voltage given as a file schedule (not a
      // scalar) is unknown here: leave it unclassified.
      const bool v_known = !line.voltage.has_value() || v_set;
      if (pu_on_system_base && !line.voltage.has_value()) {
        ++sys_base_lines;
      } else if (v_known && v <= kPerUnitVoltageMax) {
        if (pu_like_lines == 0) {
          pu_example = ref;
        }
        ++pu_like_lines;
      } else if (v_known && v >= kPhysicalVoltageMin) {
        if (physical_lines == 0) {
          phys_example = ref;
        }
        ++physical_lines;
      }
      // Per-line max capacity across both directions and all blocks.
      double tmax = 0.0;
      theta_line_uid = line.uid;
      if (line.tmax_ab.has_value()) {
        tmax = std::max(tmax, tb_sched_to_max(*line.tmax_ab));
      }
      if (line.tmax_ba.has_value()) {
        tmax = std::max(tmax, tb_sched_to_max(*line.tmax_ba));
      }
      // PLEXOS limit fields (signed ``min_*``: use the magnitude).
      for (const auto* f : {&line.max_flow,
                            &line.min_flow,
                            &line.max_rating,
                            &line.min_rating,
                            &line.overload_max_rating,
                            &line.overload_min_rating,
                            &line.outage_max_rating,
                            &line.outage_min_rating,
                            &line.conductor_rating_ab,
                            &line.conductor_rating_ba,
                            &line.equipment_rating_ab,
                            &line.equipment_rating_ba,
                            &line.security_limit_ab,
                            &line.security_limit_ba})
      {
        if (f->has_value()) {
          tmax = std::max(tmax, std::abs(tb_sched_to_max(**f)));
        }
      }
      if (line_losses::is_unrated_flow_cap(tmax)) {
        // unrated (no flow limit at all, or a placeholder cap >= 9999
        // MW such as PLP's 9999 / 99999 or a hand-written 1e30): its
        // angle drop is bounded by the physical range of the system
        // (internal #970), never by the ±2π floor (a fictitious cap of
        // 2π / x_τ MW) nor by the placeholder (which inflated theta_max
        // to the per-line ceiling, a θ bound unrelated to the network)
        unrated_x_taus.push_back(x_tau);
        continue;
      }
      const double contrib = tmax * x_tau;
      if (contrib > kPerLineThetaContrib) {
        ++clamped_lines;
      }
      theta_max_accum += std::min(contrib, kPerLineThetaContrib);
      // A controllable PST shifts the angle drop along a path by up to
      // max |α| (statically known range only).
      if (line.is_controllable_pst()) {
        double a_max = 0.0;
        for (const auto* f :
             {&line.phase_shift_min_deg, &line.phase_shift_max_deg})
        {
          if (!f->has_value()) {
            continue;
          }
          if (const auto* v = std::get_if<std::vector<double>>(&**f)) {
            for (const double d : *v) {
              a_max = std::max(a_max, std::abs(d));
            }
          } else {
            a_max = std::max(a_max, std::abs(sched_to_scalar(**f)));
          }
        }
        theta_max_accum += a_max * std::numbers::pi / 180.0;
      }
    }
  }
  if (!unrated_x_taus.empty()) {
    // the same range as the loss model of an unrated line
    // (`line_losses::physical_loss_range`); unknown (a file schedule,
    // no generator or demand data): the per-line ceiling, i.e. no cap
    const auto range = theta_physical_range(planning.system);
    for (const double x_tau : unrated_x_taus) {
      const double contrib = range > 0.0 ? range * x_tau : kPerLineThetaContrib;
      if (contrib > kPerLineThetaContrib) {
        ++clamped_lines;
      }
      theta_max_accum += std::min(contrib, kPerLineThetaContrib);
    }
    SPDLOG_INFO(
        "  Auto theta_max: {} unrated line(s) (no tmax) use the physical "
        "flow range {:.6g} MW (min(sum pmax, {:g} x peak sum lmax); 0: "
        "unknown, no cap)",
        unrated_x_taus.size(),
        range,
        line_losses::kLossRangeDemandMargin);
  }
  if (clamped_lines > 0) {
    SPDLOG_INFO(
        "  Clamped {} line(s) at theta-contrib ceiling {:.1f} rad — "
        "their tmax_ab/ba likely encodes a 'no hard cap' sentinel "
        "(e.g. converter default for missing Emergency flow limit). "
        "Soft-cap-with-penalty rows still constrain the actual flow.",
        clamped_lines,
        kPerLineThetaContrib);
  }

  if (x_taus.empty()) {
    // No line with a KVL flow term (every reactance unset, zero or a
    // zero-impedance tie): there is no median to scale by.  Keep the
    // configured / default scale_theta and theta_max — never divide by a
    // zero median.
    if (auto_scale_theta_value) {
      SPDLOG_INFO(
          "  Auto scale_theta skipped: no line with a nonzero reactance "
          "above the zero-impedance floor (all DC links / ties) — "
          "scale_theta keeps its default");
    }
    return;
  }

  // Compute median x_tau = median(X/V²).
  std::ranges::sort(x_taus);
  const auto n = x_taus.size();
  {
    const double median_x_tau = (n % 2 == 0)
        ? (x_taus[(n / 2) - 1] + x_taus[n / 2]) / 2.0
        : x_taus[n / 2];
    if (!no_auto_scale
        && opts.lp_matrix_options.kvl_row_scale.value_or(
            DefaultRef<Bool> {"lp-matrix", "kvl-row-scale"})
        && !opts.lp_matrix_options.kvl_x_ref.has_value())
    {
      opts.lp_matrix_options.kvl_x_ref = median_x_tau;
    }
  }
  if (auto_scale_theta_value) {
    const double median_x_tau = (n % 2 == 0)
        ? (x_taus[(n / 2) - 1] + x_taus[n / 2]) / 2.0
        : x_taus[n / 2];

    // scale_theta = 1 / (k_theta_auto_divisor · median(|x_tau|)).  The
    // plain 1/median would match the θ_LP coefficient to the median line's
    // flow coefficient, but θ is a node potential that accumulates ~D line
    // drops on the way to the reference bus (D ≈ 8-10 on the Chilean
    // system), so θ_LP would sit ~D× above the line flows.  Dividing by
    // ≈√D = 3 balances the KVL-row θ coefficient (~3) against the θ_LP
    // magnitude.  Benchmark (cl5y y24_S2_perf, CPLEX, 2 SDDP iterations):
    // radians κ 1.56e8 / 1.137M ticks; 1/median (≈3116) κ 1.12e7 /
    // 1.086M; 1000 κ 1.12e7 / 1.071M (best); 300 κ 1.12e7 / 1.086M.  This
    // rule gives ≈1039 on cl5y.  No rounding.
    const double auto_scale = 1.0 / (k_theta_auto_divisor * median_x_tau);
    opts.model_options.scale_theta = auto_scale;
    SPDLOG_INFO(
        "  Auto scale_theta = {:.6g} (θ_LP = scale_theta · θ; "
        "1/(3·median X/V²), median {:.6g} of {} line x_tau values)",
        auto_scale,
        median_x_tau,
        n);
  }

  // theta_max = Σ_l (tmax_l · x_τ_l) — a topology-aware upper bound on
  // the largest possible θ-spread between any two buses in the
  // network.  Each line `l` carrying `f_l = tmax_l` contributes
  // `tmax_l · x_τ_l` to the angle drop along its endpoints; the
  // worst-case θ_a − θ_b across the whole network is at most the sum
  // of those drops along a single path, bounded above by the sum
  // over all lines.  Using this as the bound on every theta column
  // ensures `bus_lp.cpp::lazy_add_theta` never artificially caps line
  // flows below `tmax` (the ±2π hardcoded default would have done so
  // whenever `tmax · x_τ > 2π`, e.g. on IEEE 9-bus where
  // `250 MW · 0.0576 = 14.4 rad ≫ 2π = 6.28 rad`).  Honour an
  // explicit user override.  Independent of `scale_theta`: the bound
  // is on the physical angle, whatever its column scale.
  if (auto_theta_max) {
    // Floor at default (`2π`) so very small networks don't end up
    // with theta_max ≪ 1 and lose simplex / IPM headroom.  Ceiling
    // at ``kThetaMaxCeiling`` (1e5 rad) keeps the angle column bound
    // numerically tractable even if many lines hit the per-line
    // contribution ceiling — CPLEX/HiGHS lose precision once
    // ``|θ| ≫ 1e5`` and the IPM normal-equation system becomes
    // ill-conditioned.  Real fixtures fall comfortably inside the
    // band (case14_base auto theta_max ≈ 2007 rad).
    constexpr double kThetaMaxCeiling = 1e5;
    const double theta_max =
        std::clamp(theta_max_accum,
                   PlanningOptionsLP::default_theta_max.value(),
                   kThetaMaxCeiling);
    opts.model_options.theta_max = theta_max;
    if (theta_max_accum > kThetaMaxCeiling) {
      SPDLOG_INFO(
          "  Auto theta_max = {:.6g} (capped at {:.0g} — raw "
          "Σ_l tmax_l · x_τ_l = {:.6g} exceeded sanity ceiling)",
          theta_max,
          kThetaMaxCeiling,
          theta_max_accum);
    } else {
      SPDLOG_INFO("  Auto theta_max = {:.6g}  (Σ_l tmax_l · |x_τ_l| = {:.6g})",
                  theta_max,
                  theta_max_accum);
    }
  }
  if (no_auto_scale) {
    return;
  }

  // P0-3 — unit-consistency validation.
  //
  // The Kirchhoff coefficient x_tau = τ·X/V² must live in a single unit
  // system across the whole network.  A model that mixes per-unit-like
  // lines (V unset or ~1) with physical lines (V in kV, X in Ω) spreads
  // x_tau over many decades for no physical reason: report it as an error,
  // naming both voltage classes.  A large spread inside ONE unit system
  // can be physical (e.g. a Kron-reduced network keeps station couplers
  // with X ~ 1e-7 pu next to weak fill-in equivalents with X ~ 1e3 pu):
  // the LP still solves, so only warn and name the extreme lines.
  const auto describe = [&](const XTauLineRef& r) -> std::string
  {
    std::string voltage = pu_on_system_base
        ? "V=unset (per-unit on the system base)"
        : "V=unset (per-unit)";
    if (r.v_set) {
      voltage = std::format("V={:.6g}", r.v);
    } else if (r.line->voltage.has_value()) {
      voltage = "V=schedule (taken as 1)";
    }
    return std::format("uid {} '{}' (X={:.3e}, {}, x_tau={:.3e})",
                       r.line->uid,
                       r.line->name,
                       r.x,
                       voltage,
                       r.x_tau);
  };
  const double min_x_tau = x_taus.front();
  const double max_x_tau = x_taus.back();
  if (min_x_tau > 0.0) {
    const double spread = max_x_tau / min_x_tau;
    constexpr double kSpreadWarn = 1e4;
    if (spread <= kSpreadWarn) {
      return;
    }
    // a declared convention (`line_impedance_units`) replaces the
    // voltage heuristic: low-voltage Ω lines are genuine under ohm_kv
    if (pu_like_lines > 0 && physical_lines > 0
        && !mo.line_impedance_units.has_value())
    {
      SPDLOG_ERROR(
          "  Line x_tau = X/V² spread is {:.3e} (max={:.3e}, min={:.3e}) "
          "across {} lines, and the lines mix voltage conventions: {} "
          "per-unit-like (voltage unset or <= {:g}, e.g. line {}) and {} "
          "physical (voltage >= {:g} kV, e.g. line {}) — mixed unit systems "
          "likely (per-unit vs kV/Ω).  Check Line.voltage and "
          "Line.reactance: either every line in per-unit or every line in "
          "kV with X in Ω.",
          spread,
          max_x_tau,
          min_x_tau,
          n,
          pu_like_lines,
          kPerUnitVoltageMax,
          describe(pu_example),
          physical_lines,
          kPhysicalVoltageMin,
          describe(phys_example));
      return;
    }
    std::string_view unit_system = "no per-unit / kV mix";
    if (physical_lines > 0 && sys_base_lines > 0) {
      unit_system = "kV/Ω lines and per-unit lines on the system base";
    } else if (physical_lines > 0) {
      unit_system = "every classified line has V >= 10";
    } else if (sys_base_lines > 0 && pu_like_lines == 0) {
      unit_system = "every classified line is per-unit on the system base";
    } else if (pu_like_lines > 0) {
      unit_system = "every classified line has V unset or <= 2";
    }
    SPDLOG_WARN(
        "  Line x_tau = X/V² spread is {:.3e} across {} lines of a single "
        "unit system ({}): min at line {}, max at line {}.  The spread "
        "looks physical (e.g. station couplers next to weak equivalent "
        "lines); auto scale_theta (scale_theta unset) follows the median "
        "x_tau, but the extremes widen the KVL coefficient range.  To "
        "narrow it, merge station couplers / zero-impedance ties into one "
        "bus, or set model_options.tiny_reactance_mode = tie with "
        "dc_line_reactance_threshold above the coupler x_tau.",
        spread,
        n,
        unit_system,
        describe(min_ref),
        describe(max_ref));
  }
}

// ── Scenario probability renormalisation ─────────────────────────────────

void PlanningLP::renormalize_scenario_probabilities(Planning& planning)
{
  auto& scenario_array = planning.simulation.scenario_array;
  const auto& scene_array = planning.simulation.scene_array;

  if (scenario_array.empty()) {
    return;
  }

  // Build a per-scenario "is in an active scene" mask.  A scenario is
  // part of the active subproblem iff (a) its parent scene is active
  // (or scene_array is empty, in which case ``create_scene_array``
  // synthesises a single default scene covering all scenarios) AND
  // (b) the scenario itself has ``active`` not explicitly set to
  // false.  We rescale only the scenarios in this set.
  std::vector<bool> in_active_scene(scenario_array.size(), false);
  if (scene_array.empty()) {
    std::ranges::fill(in_active_scene, true);
  } else {
    for (const auto& scene : scene_array) {
      if (!scene.is_active()) {
        continue;
      }
      const auto first = scene.first_scenario;
      const auto count = (scene.count_scenario == std::dynamic_extent)
          ? (scenario_array.size() - first)
          : scene.count_scenario;
      const auto end = std::min(first + count, scenario_array.size());
      for (auto i = first; i < end; ++i) {
        in_active_scene[i] = true;
      }
    }
  }

  // The in-scope scenarios: in an active scene and themselves active.
  auto in_scope = std::views::zip(scenario_array, in_active_scene)
      | std::views::filter(
                      [](const auto& sc_active)
                      {
                        const auto& [sc, active] = sc_active;
                        return active && sc.is_active();
                      })
      | std::views::elements<0>;

  // Sum probability mass over the active subset.
  double total = 0.0;
  std::size_t n_active = 0;
  for (const auto& sc : in_scope) {
    total += sc.probability_factor.value_or(1.0);
    ++n_active;
  }

  // Three outcomes:
  //  * total == 0 → degenerate input (every active scenario has
  //    probability_factor == 0).  Cannot rescale; warn loudly.
  //  * |total - 1| <= 1e-12 → already normalised; silent no-op
  //    (this is the common path for fresh JSON whose authors put
  //    in pre-computed probabilities that already sum to 1).
  //  * otherwise → rescale.
  constexpr double kTotalTol = 1e-12;
  if (total <= 0.0) {
    if (n_active > 0) {
      SPDLOG_WARN(
          "Scenario probabilities: every one of {} active scenario(s) has "
          "probability_factor == 0; LP cost coefficients will be all-zero "
          "for the cost-to-go objective.  Check the input JSON.",
          n_active);
    }
    return;
  }
  if (std::abs(total - 1.0) <= kTotalTol) {
    SPDLOG_DEBUG(
        "Scenario probabilities: {} active scenario(s) already sum to 1.0",
        n_active);
    return;
  }

  // Rescale every in-scope scenario's probability_factor by 1/total.
  // Out-of-scope scenarios (those in inactive scenes or themselves
  // marked inactive) keep their original values — they don't enter
  // any LP, so the values are inconsequential, but leaving them
  // untouched preserves round-trip readability of the JSON.
  const double scale = 1.0 / total;
  for (auto& sc : in_scope) {
    sc.probability_factor = sc.probability_factor.value_or(1.0) * scale;
  }
  SPDLOG_INFO(
      "Scenario probabilities: renormalised {} active scenario(s) — total "
      "mass {:.6f} → 1.0 (scale = {:.6g})",
      n_active,
      total,
      scale);
}

// ── Adaptive line-loss row scaling ───────────────────────────────────────

void PlanningLP::auto_scale_loss_link(Planning& planning)
{
  auto& opts = planning.options;

  // Global kill switch: respect `auto_scale = false` (`--no-scale`).
  if (!opts.model_options.auto_scale.value_or(
          PlanningOptionsLP::default_auto_scale))
  {
    return;
  }
  // Honour any explicit setting (model_options or top-level not exposed
  // for this option — model_options is the only path).
  if (opts.model_options.scale_loss_link.has_value()) {
    return;
  }

  // Skip when single-bus mode.  Post-§11: legacy top-level mirror
  // removed; single source is model_options.
  if (opts.model_options.use_single_bus.value_or(
          PlanningOptionsLP::default_use_single_bus))
  {
    return;
  }

  const auto sched_to_scalar = [](const auto& sched) -> double
  {
    if (std::holds_alternative<double>(sched)) {
      return std::get<double>(sched);
    }
    if (std::holds_alternative<std::vector<double>>(sched)) {
      const auto& vec = std::get<std::vector<double>>(sched);
      if (!vec.empty()) {
        return vec.front();
      }
    }
    return 0.0;
  };

  // Collect R/V² values across every line that contributes a PWL loss row.
  // The loss-link row's smallest coefficient is loss_1 = seg_width · R / V²;
  // for global row scaling we drop seg_width (per-line / per-block) and
  // pick a power-of-10 multiplier from median(R/V²) so the per-unit factor
  // is lifted symmetrically across the network.
  //
  // Only lines whose loss model stamps a loss-link row count: not the
  // lossless (`none`) and single-secant (`linear`) modes, and not the
  // LinDistFlow zero-impedance ties, which are lossless unless
  // `tie_line_losses` (Kirchhoff ties already lost their R in
  // `validate_line_reactance`).
  const LdfLineClassifier ldf {planning};
  const auto& lopts = ldf.options();
  std::vector<double> r_over_v2;
  r_over_v2.reserve(planning.system.line_array.size());
  for (const auto& line : planning.system.line_array) {
    if (!line.resistance.has_value()) {
      continue;
    }
    const double R = sched_to_scalar(*line.resistance);
    if (R <= 0.0) {
      continue;
    }
    const auto mode =
        line_losses::resolve_mode(line, lopts, /*has_expansion=*/false);
    if (mode == LineLossesMode::none || mode == LineLossesMode::linear) {
      continue;
    }
    if (!lopts.tie_line_losses() && ldf.tie(line)) {
      continue;
    }
    double v = 1.0;
    if (line.voltage.has_value()) {
      const double vs = sched_to_scalar(*line.voltage);
      if (vs > 0.0) {
        v = vs;
      }
    }
    const double V2 = v * v;
    if (V2 <= 0.0) {
      continue;
    }
    r_over_v2.push_back(R / V2);
  }

  if (r_over_v2.empty()) {
    return;
  }

  std::ranges::sort(r_over_v2);
  const auto n = r_over_v2.size();
  const double median_rv2 = (n % 2 == 0)
      ? (r_over_v2[(n / 2) - 1] + r_over_v2[n / 2]) / 2.0
      : r_over_v2[n / 2];

  if (median_rv2 <= 0.0) {
    return;
  }

  // Power-of-10 lift: pick s = 10^round(−log10(median(R/V²))).  This puts
  // the median line's seg_1 coefficient (≈ seg_width · median_rv2) within a
  // factor of √10 of `seg_width`, which is in MW for typical PLP cases.
  // Clamp to [1, 1e9] so we don't overscale a model that already has
  // R/V² ≈ 1 (per-unit data).
  const double exponent = std::round(-std::log10(median_rv2));
  const double scale_raw = std::pow(10.0, exponent);
  const double scale = std::clamp(scale_raw, 1.0, 1.0e9);

  if (scale <= 1.0) {
    // Already well-conditioned (per-unit input or large R/V²).  Don't set
    // the option; downstream falls back to 1.0 (no-op).
    SPDLOG_INFO(
        "  Auto scale_loss_link skipped: median(R/V²) = {:.3e} across "
        "{} line(s) — no lift needed",
        median_rv2,
        n);
    return;
  }

  opts.model_options.scale_loss_link = scale;
  SPDLOG_INFO(
      "  Auto scale_loss_link = {:.3e} (median R/V² = {:.3e} across "
      "{} line(s); seg_1 lifts to ~seg_width · {:.3e})",
      scale,
      median_rv2,
      n,
      median_rv2 * scale);
}

// Storage energy auto-scaling (auto_scale_reservoirs, _lng_terminals,
// _storage) lives in planning_lp_storage_scale.cpp.

void PlanningLP::tighten_scene_phase_links(phase_systems_t& phase_systems,
                                           SimulationLP& simulation)
{
  for (auto& sys : phase_systems) {
    auto& links = sys.pending_state_links();
    for (const auto& link : links) {
      auto prev_var = simulation.state_variable(link.prev_key);
      if (prev_var) {
        prev_var->get().add_dependent_variable(link.here_key, link.here_col);
      } else {
        // Producer-side StateVariable was never registered: the previous
        // phase's element either didn't run or chose not to publish an
        // efin/state column for this (scenario, stage).  The legitimate
        // case is commissioning — a state-carrying storage that enters
        // the system in this phase (`validate_planning` rejects the
        // re-activation of a retired one).  Its incoming state is then not
        // linked to any predecessor.  Once per element (every scene and
        // aperture would repeat it).
        warn_once_per_key(
            std::format("state_link:{}:{}:{}",
                        link.prev_key.class_name,
                        link.prev_key.uid,
                        link.prev_key.col_name),
            "{} uid={}: no state from the previous phase for '{}' (first at "
            "prev_stage_uid={} scene={} prev_phase={}) — the element enters "
            "the system there (commissioning), so its initial state is not "
            "linked to a predecessor: it is free within the element's "
            "storage bounds.  Logged once per element.",
            link.prev_key.class_name,
            link.prev_key.uid,
            link.prev_key.col_name,
            link.prev_key.stage_uid,
            link.prev_key.lp_key.scene_index,
            link.prev_key.lp_key.phase_index);
      }
    }
    links.clear();
    links.shrink_to_fit();
  }

  // Drop write-out-only collections under compress mode.
  // `physical_eini_from_cache` reads `li.get_col_sol()[eini_col]`
  // directly from the current sys — no element lookup, no
  // cross-phase traversal, no StateVariable lookup.  All 22
  // non-HasUpdateLP `Collection<X>` types are therefore dead weight
  // after `add_to_lp` + `flatten`.  `write_out` calls
  // `rebuild_collections_if_needed()` to revive every type from the
  // parsed `System` data when needed.
  for (auto&& sys : phase_systems) {
    sys.clear_disposable_collections();
  }
}

void PlanningLP::install_aperture_wet_orders()
{
  auto wet = compute_aperture_wet_orders(m_planning_);
  if (!wet.unverifiable.empty()) {
    SPDLOG_DEBUG(
        "aperture_order=auto: {} phase(s) keep their Phase.apertures order "
        "(not rankable): {}",
        wet.unverifiable.size(),
        wet.unverifiable.front());
  }
  m_simulation_.set_aperture_wet_energies(std::move(wet.energies));
  if (wet.orders.empty()) {
    return;
  }
  SPDLOG_INFO(
      "  aperture_order=auto: {} of {} phase(s) re-ranked wettest -> driest "
      "by inflow energy (an index over Phase.apertures; the lists are "
      "unchanged); set sddp_options.aperture_order=\"given\" to keep the "
      "written order",
      wet.orders.size(),
      wet.ranked);
  m_simulation_.set_aperture_wet_orders(std::move(wet.orders));
}

void PlanningLP::build_aperture_systems(const LpMatrixOptions& flat_opts)
{
  // Aperture systems are a SDDP backward-pass construct only; nothing to do
  // for the monolithic single-solve method.
  if (m_options_.method_type_enum() == MethodType::monolithic) {
    return;
  }

  auto&& scenes = m_simulation_.scenes();
  auto&& phases = m_simulation_.phases();
  const auto num_scenes = static_cast<std::size_t>(std::ssize(scenes));
  const auto num_phases = static_cast<std::size_t>(std::ssize(phases));

  // Resolve the file for each phase: Phase override → global sddp_options.
  const auto global_name = m_options_.sddp_aperture_system_file();
  const OptName global_file =
      global_name.empty() ? OptName {} : OptName {global_name};

  StrongIndexVector<PhaseIndex, OptName> per_phase(num_phases);
  bool any = false;
  for (auto&& [pi, ph] : enumerate<PhaseIndex>(phases)) {
    per_phase[pi] =
        resolve_aperture_system_file(ph.aperture_system_file(), global_file);
    any = any || per_phase[pi].has_value();
  }
  if (!any) {
    return;  // leave m_aperture_systems_ empty → aperture_system() == nullptr
  }

  // Resolve solver name + low-memory hint exactly as create_systems does
  // (aperture systems only ever run under sddp/cascade).
  auto resolved_opts = flat_opts;
  if (resolved_opts.solver_name.empty()) {
    // Planning-level pin first (options.lp_matrix_options.solver_name —
    // programmatic, e.g. a test fixture pinning itself away from a
    // backend); only when that is also empty fall through to the process
    // default (GTOPT_SOLVER env / plugin priority).  Without this step
    // the pin was silently ignored and cascade levels always re-resolved
    // to the default solver.
    resolved_opts.solver_name = m_options_.lp_solver_name();
  }
  if (resolved_opts.solver_name.empty()) {
    resolved_opts.solver_name =
        std::string(SolverRegistry::instance().default_solver());
  }
  if (resolved_opts.low_memory_mode == LowMemoryMode::off) {
    resolved_opts.low_memory_mode = m_options_.sddp_low_memory();
    resolved_opts.memory_codec = m_options_.sddp_memory_codec();
  }
  resolved_opts.memory_checksum = m_options_.sddp_memory_checksum();
  // Aperture cells spill their label metadata to the same run-lifetime store
  // (keyed per (kind, scene, phase) — the SystemKind discriminator keeps them
  // distinct from their forward siblings).
  resolved_opts.name_store = m_name_store_.get();

  const auto input_dir = std::string(m_options_.input_directory());

  // Load + preprocess each distinct reduced System once, keyed by resolved
  // path.  unordered_map gives reference stability, so the `System&` handed
  // to each SystemLP stays valid as more files are inserted.
  const auto get_system = [&](const Name& file) -> System&
  {
    const auto key = resolve_system_file(file, input_dir).string();
    if (const auto it = m_aperture_owned_systems_.find(key);
        it != m_aperture_owned_systems_.end())
    {
      return it->second;
    }
    // Finished like the main case: the reduced file's user constraint
    // files are expanded under the run's options (`finish_loading_system`).
    auto loaded =
        load_system_with_model_options(file, input_dir, m_planning_.options);
    SPDLOG_INFO(
        "  aperture system '{}': loaded {} user constraints from {} PAMPL "
        "file(s)",
        file,
        loaded.summary.user_constraints,
        loaded.summary.constraint_files);
    // NOTE: loaded.model_options is intentionally not applied yet — this
    // milestone swaps the System network only; the model_options override
    // (single-bus / no-Kirchhoff backward model) is a documented follow-up.
    System sys = std::move(loaded.system);
    const auto declared_commitments = declared_commitment_names(sys);
    sys.expand_batteries(m_options_.battery_commitment_uniform(),
                         m_options_.model_options().battery_flow_mode,
                         m_options_.battery_commitment_synthetic());
    sys.expand_reservoir_constraints();
    sys.expand_datacenters();
    sys.expand_operating_maps(m_options_.operating_map_mode());
    sys.fold_legacy_fuel_emission_factors();
    sys.expand_fuel_emission_sources();
    sys.expand_link_emission_sources();
    sys.expand_emission_sources();
    sys.fold_legacy_emission_rate();
    sys.expand_lng_plant_emission_sources();
    sys.expand_gas_turbine_emission_sources();
    sys.fold_legacy_profiles();
    sys.fold_legacy_simple_commitments();
    sys.setup_reference_bus(m_options_);
    sys.expand_ac_reserve(m_options_);
    sys.expand_regulation_ponds(m_options_);
    check_no_synthesized_commitment(
        sys, declared_commitments, m_options_.method_type_enum());
    return m_aperture_owned_systems_.emplace(key, std::move(sys)).first->second;
  };

  SPDLOG_INFO(
      "  Building aperture systems (SDDP backward-pass reduced model): "
      "{} distinct file(s)",
      [&]
      {
        std::unordered_set<std::string> files;
        for (auto&& f : per_phase) {
          if (f) {
            files.insert(*f);
          }
        }
        return files.size();
      }());

  m_aperture_systems_ = scene_phase_ap_t(num_scenes);
  for (auto&& [si, scene] : enumerate<SceneIndex>(scenes)) {
    auto& row = m_aperture_systems_[si];
    row = phase_ap_systems_t(num_phases);
    for (auto&& [pi, phase] : enumerate<PhaseIndex>(phases)) {
      const auto& per_phase_sys = per_phase[pi];
      if (!per_phase_sys.has_value()) {
        continue;
      }
      row[pi].emplace(get_system(*per_phase_sys),
                      m_simulation_,
                      phase,
                      scene,
                      resolved_opts,
                      SystemKind::aperture);
    }
    // Resolve cross-phase aperture state links.  `state_variable(prev_key)`
    // self-routes to the aperture registry via `prev_key.lp_key.kind`
    // (stamped by SystemContext).  Sparse phases whose producer has no
    // aperture system simply find no producer — the backward pass falls
    // back to the forward system for those, so no warning is emitted here.
    for (auto& cell : row) {
      if (!cell.has_value()) {
        continue;
      }
      auto& links = cell->pending_state_links();
      for (const auto& link : links) {
        if (auto prev_var = m_simulation_.state_variable(link.prev_key)) {
          prev_var->get().add_dependent_variable(link.here_key, link.here_col);
        }
      }
      links.clear();
      links.shrink_to_fit();
    }
  }
}

auto PlanningLP::make_name_store(const LpMatrixOptions& flat_opts,
                                 const PlanningOptionsLP& options)
    -> std::unique_ptr<LpNameSpillStore>
{
  // Spill only when names are kept (lp_file / lp_debug / lp_error →
  // col/row_with_names) AND under a multi-cell method.  Monolithic keeps a
  // single resident LP whose label metadata is cheap and forces
  // low_memory=off (the spill site never fires), so a store there would just
  // be an idle worker thread + empty temp dir.
  const bool names = flat_opts.col_with_names || flat_opts.row_with_names;
  if (!names || options.method_type_enum() == MethodType::monolithic) {
    return nullptr;
  }
  return std::make_unique<LpNameSpillStore>(
      std::filesystem::path(options.log_directory()) / "lp_name_meta");
}

auto PlanningLP::make_spill_store(const LpMatrixOptions& flat_opts,
                                  const PlanningOptionsLP& options)
    -> std::unique_ptr<SpillStore>
{
  const auto plan_storage =
      flat_opts.output_plan_storage.value_or(options.output_plan_storage());
  const auto aperture_storage = flat_opts.aperture_resident_storage.value_or(
      options.aperture_resident_storage());
  const auto cache_storage = flat_opts.solution_cache_storage.value_or(
      options.solution_cache_storage());
  if ((plan_storage != ResidentStorage::disk
       && aperture_storage != ResidentStorage::disk
       && cache_storage != ResidentStorage::disk)
      || options.method_type_enum() == MethodType::monolithic)
  {
    return nullptr;
  }
  return std::make_unique<SpillStore>(SpillStore::unique_dir(
      std::filesystem::path(options.output_directory()), ".gtopt-spill"));
}

auto PlanningLP::create_systems(System& system,
                                SimulationLP& simulation,
                                const PlanningOptionsLP& options,
                                const LpMatrixOptions& flat_opts,
                                LpNameSpillStore* name_store,
                                SpillStore* spill_store)
    -> scene_phase_systems_t
{
  warn_battery_commitment_under_decomposition(system, options);
  const auto declared_commitments = declared_commitment_names(system);
  system.expand_batteries(options.battery_commitment_uniform(),
                          options.model_options().battery_flow_mode,
                          options.battery_commitment_synthetic());
  system.expand_reservoir_constraints();
  system.expand_datacenters();
  system.expand_operating_maps(options.operating_map_mode());
  system.fold_legacy_fuel_emission_factors();
  system.expand_fuel_emission_sources();
  system.expand_link_emission_sources();
  system.expand_emission_sources();
  system.fold_legacy_emission_rate();
  system.expand_lng_plant_emission_sources();
  system.expand_gas_turbine_emission_sources();
  system.fold_legacy_profiles();
  system.fold_legacy_simple_commitments();
  system.setup_reference_bus(options);
  system.expand_ac_reserve(options);
  system.expand_regulation_ponds(options);
  check_no_synthesized_commitment(
      system, declared_commitments, options.method_type_enum());

  // Enable per-cell AMPL variable registration when user constraints
  // exist (or any future consumer that calls find_ampl_col).  Without
  // user constraints, the map stays empty and add_ampl_variable is a
  // no-op — saving allocation/hashing overhead.  UserModel bundles
  // (piece 3) carry their own vars + constraints that reference / register
  // AMPL columns, so they enable the registry too; so do the operation
  // tables that read the previous stage's solution (`prev_sol`).
  if (!system.user_constraint_array.empty() || !system.user_model_array.empty()
      || reads_previous_solution(system.operation_table_array))
  {
    simulation.set_need_ampl_variables(/*v=*/true);
  }

  // Cross-phase `_prev` chaining (`model_options.prev_stage_link =
  // "phase"`): collect the (class, element, attribute) triples referenced
  // as `<attr>_prev` by some user constraint, BEFORE any cell builds, so
  // the producing phase's cell can register its terminal column as a
  // cross-phase state source (see `register_prev_phase_state_sources` in
  // system_lp.cpp).  Parse failures are ignored here: the per-cell
  // `UserConstraintLP` constructor re-parses the same expression and
  // raises the authoritative diagnostic.
  if (options.prev_stage_link() == PrevStageLink::phase
      && !system.user_constraint_array.empty())
  {
    auto* cache = options.input_options().effective_uc_expression_cache()
        ? &simulation.uc_expression_cache()
        : nullptr;
    for (const auto& uc : system.user_constraint_array) {
      if (uc.expression.empty() || !uc.active.value_or(true)) {
        continue;
      }
      try {
        const auto expr = parse_shared_uc_expression(
            cache, uc.name, uc.expression, options.pampl_limits());
        for (const auto& ref : expr_prev_link_refs(*expr)) {
          simulation.record_prev_link_request(ref.element_type,
                                              ref.element_id,
                                              ref.attribute,
                                              ref.all_elements);
        }
      } catch (const std::exception&) {
        // deferred to the UserConstraintLP constructor's parse
      }
    }
  }

  // Note: AMPL element-name and compound registries are populated by
  // SystemLP's constructor under std::call_once on
  // SimulationLP::ampl_registry_flag(), so the registry is filled
  // exactly once regardless of whether construction goes through
  // PlanningLP or directly via tests.

  auto&& scenes = simulation.scenes();
  auto&& phases = simulation.phases();

  const auto num_scenes = std::ssize(scenes);
  const auto num_phases = std::ssize(phases);

  // Pre-resolve the solver name on the main thread so worker threads
  // don't race through the plugin registry in parallel.  This triggers
  // the "Loaded solver plugin" log before the "Building LP" banner so
  // the output order reflects setup → pool → build.
  auto resolved_opts = flat_opts;
  // Thread the run-lifetime spill store down to each cell's
  // `create_linear_interface` (null disables spilling).
  resolved_opts.name_store = name_store;
  resolved_opts.spill_store = spill_store;
  if (resolved_opts.solver_name.empty()) {
    // Planning-level pin first (options.lp_matrix_options.solver_name —
    // programmatic, e.g. a test fixture pinning itself away from a
    // backend); only when that is also empty fall through to the process
    // default (GTOPT_SOLVER env / plugin priority).  Without this step
    // the pin was silently ignored and cascade levels always re-resolved
    // to the default solver.
    resolved_opts.solver_name = options.lp_solver_name();
  }
  if (resolved_opts.solver_name.empty()) {
    resolved_opts.solver_name =
        std::string(SolverRegistry::instance().default_solver());
  }

  // Propagate low-memory hint from planning options into flat_opts so
  // SystemLP::create_lp can branch on it.  SDDP and cascade methods both
  // honor `sddp_options.low_memory_mode`; the monolithic method is
  // single-solve per (scene, phase) so the lazy-rebuild path adds cost
  // (extra backend reconstruct + decompress) without the iteration
  // amortisation that justifies it under SDDP.  Force `off` for
  // monolithic regardless of any user override, warning when the
  // override is dropped.
  {
    const auto method = options.method_type_enum();
    if (method == MethodType::monolithic) {
      if (resolved_opts.low_memory_mode != LowMemoryMode::off) {
        SPDLOG_WARN(
            "  low_memory={} requested but ignored for monolithic mode "
            "(single solve per cell, no amortisation) — forcing off",
            enum_name(resolved_opts.low_memory_mode));
        resolved_opts.low_memory_mode = LowMemoryMode::off;
      }
    } else if (resolved_opts.low_memory_mode == LowMemoryMode::off
               && (method == MethodType::sddp || method == MethodType::cascade))
    {
      resolved_opts.low_memory_mode = options.sddp_low_memory();
      resolved_opts.memory_codec = options.sddp_memory_codec();
    }
    resolved_opts.memory_checksum = options.sddp_memory_checksum();
    // SDDP / cascade under `off`: drop the disposable collections after
    // each cell's build and rebuild them for write_out, as compress does.
    if (resolved_opts.low_memory_mode == LowMemoryMode::off
        && (method == MethodType::sddp || method == MethodType::cascade))
    {
      // `lp_matrix_options.drop_element_collections` (default true);
      // false keeps them resident, the previous behaviour.
      resolved_opts.drop_disposable_collections =
          resolved_opts.drop_element_collections.value_or(
              options.drop_element_collections());
    }
    // `lp_matrix_options.output_plan` (default capture): only cells whose
    // collections are dropped record a plan (`SystemLP` checks).
    // Unset under `low_memory = compress`: `rebuild`, since the
    // capture keeps every type its plan cannot replay resident (see
    // `PlanningOptionsLP::output_plan(LowMemoryMode)`).
    resolved_opts.output_plan =
        resolved_opts.output_plan.value_or(options.output_plan(
            resolved_opts.low_memory_mode, resolved_opts.memory_codec));
    // `lp_matrix_options.output_plan_max_cells` (default 1024, 0 = no
    // cap): a captured cell keeps the types its plan cannot replay
    // resident until write-out, tens of MB per cell on a large system
    // (PNCP 2024-1: ~53 MB x 4998 cells), so a run with more cells
    // than the cap writes out through the rebuild.
    const auto max_cells = resolved_opts.output_plan_max_cells.value_or(
        options.output_plan_max_cells());
    if (resolved_opts.output_plan == OutputPlanMode::capture
        && output_plan_capped(num_scenes * num_phases, max_cells))
    {
      SPDLOG_INFO(
          "  output_plan: {} cells > output_plan_max_cells = {}: rebuild "
          "write-out (set output_plan_max_cells = 0 to capture anyway)",
          num_scenes * num_phases,
          max_cells);
      resolved_opts.output_plan = OutputPlanMode::rebuild;
    }
    resolved_opts.aperture_resident_collections =
        resolved_opts.aperture_resident_collections.value_or(
            options.aperture_resident_collections());
    resolved_opts.output_plan_storage =
        resolved_opts.output_plan_storage.value_or(
            options.output_plan_storage());
    // Unset per-cell resident storages follow the RESOLVED low_memory
    // mode: packed (`compressed`) under `compress`, `memory` otherwise.
    // An explicit setting (planning JSON or caller) always wins.
    resolved_opts.aperture_resident_storage =
        resolved_opts.aperture_resident_storage.value_or(
            options.aperture_resident_storage(resolved_opts.low_memory_mode,
                                              resolved_opts.memory_codec));
    resolved_opts.solution_cache_storage =
        resolved_opts.solution_cache_storage.value_or(
            options.solution_cache_storage(resolved_opts.low_memory_mode,
                                           resolved_opts.memory_codec));
  }

  PlanningLP::scene_phase_systems_t all_systems(scenes.size());

  // `BuildMode` selects the granularity of LP assembly parallelism:
  //   - `serial`:         no work pool; build every (scene, phase) cell
  //                        in the calling thread.  Matches a genuine
  //                        pre-parallel baseline — no pool submit, no
  //                        build buffer, no move/merge overhead.
  //                        Ignores `--cpu-factor`.
  //   - `scene_parallel`: one pool task per scene; each task builds its
  //                        scene's phases sequentially into its own
  //                        `phase_systems_t` and runs
  //                        `tighten_scene_phase_links` before returning.
  //                        Coarser granularity, lower pool-submit and
  //                        malloc-arena contention — the pre-00c605d7
  //                        default and current default.
  //   - `full_parallel`:  one pool task per (scene × phase) cell,
  //                        materialised into a `build_buf` and moved
  //                        into `all_systems` during a sequential merge
  //                        pass.  Maximum concurrency, highest per-cell
  //                        overhead.  The custom SystemLP move-ctor
  //                        re-points the embedded SystemContext back-
  //                        reference and rebuilds its
  //                        `m_collection_ptrs_` interior-pointer table
  //                        to the new owner, so post-move SystemLPs are
  //                        valid even though the build buffer holds
  //                        them at a different address.
  //
  // Cross-phase state-variable links are queued (`PendingStateLink`)
  // inside each SystemLP and resolved by `tighten_scene_phase_links`.
  // That routine only touches state variables for a given scene, so it
  // is safe to run in-thread under `scene_parallel` and `serial`, and
  // in a sequential merge pass under `full_parallel`.
  //
  // Honors the CLI `--cpu-factor` flag (routed through
  // `sddp_options.pool_cpu_factor`) for both parallel modes.
  const auto build_mode = options.build_mode_enum();
  const auto build_cpu_factor = options.build_pool_cpu_factor();

  // `lp_matrix_options.lp_build_threads` unset (or <= 0): split the
  // physical cores between the cells built at once, so the flatten /
  // Ruiz loops of a single big cell use the whole host while a many-cell
  // build stays serial inside each cell (no oversubscription).
  // An explicit value (caller, else the planning JSON) is kept; this runs
  // before `SystemLP` fills the unset fields from the planning options.
  if (!resolved_opts.lp_build_threads.has_value()) {
    resolved_opts.lp_build_threads = options.lp_build_threads();
  }
  if (resolved_opts.lp_build_threads.value_or(0) <= 0) {
    const std::size_t concurrent_cells = [&] -> std::size_t
    {
      switch (build_mode) {
        case BuildMode::serial:
          return 1;
        case BuildMode::scene_parallel:
          return num_scenes;
        default:
          return num_scenes * num_phases;
      }
    }();
    resolved_opts.lp_build_threads = static_cast<int>(std::max<std::size_t>(
        1,
        physical_concurrency() / std::max<std::size_t>(1, concurrent_cells)));
  }

  SPDLOG_INFO("  Building LP: {} scene(s) × {} phase(s) [mode={}]",
              num_scenes,
              num_phases,
              enum_name(build_mode));
  SPDLOG_INFO("  lp_build_threads={} (flatten / Ruiz threads per cell)",
              resolved_opts.lp_build_threads.value_or(1));

  if (resolved_opts.low_memory_mode == LowMemoryMode::compress
      && resolved_opts.dedup_registry == nullptr)
  {
    resolved_opts.dedup_registry = std::make_shared<FlatLpDedupRegistry>();
  }
  if (resolved_opts.low_memory_mode != LowMemoryMode::off) {
    const auto effective_codec = select_codec(resolved_opts.memory_codec);
    SPDLOG_INFO("  low_memory={} (memory codec: {}, checksum: {})",
                enum_name(resolved_opts.low_memory_mode),
                codec_name(effective_codec),
                resolved_opts.memory_checksum ? "xxh3" : "off");
  }

  const auto build_start = std::chrono::steady_clock::now();

  // Parallelism instrumentation: track peak concurrent cell-builders,
  // total per-cell CPU time, and the set of worker thread IDs that
  // actually ran cells.  After the join, we log
  //   parallelism = total_cell_cpu / wall_time
  // so the user can see at a glance whether the pool is truly running
  // tasks concurrently or whether some hidden serialization (global
  // mutex, plugin loader, etc.) is forcing cells through one at a time.
  // Under `serial` the peak stays at 1 and `worker_threads` reports the
  // single calling thread — which is the whole point of that mode.
  std::atomic<int> active_cells {0};
  std::atomic<int> peak_active {0};
  std::atomic<std::int64_t> total_cell_us {0};
  std::atomic<std::size_t> cells_done {0};
  std::mutex tid_mutex;
  std::unordered_set<std::size_t> worker_tids;

  // Shared per-cell timing helper used by all three build modes so the
  // summary log stays consistent regardless of granularity.  Callers
  // pass an `emplace_fn` that performs the actual SystemLP
  // construction into whatever storage slot this mode uses (build_buf
  // cell for `full_parallel`, `phase_systems_t::emplace_back` for the
  // other two).
  auto build_cell = [&]([[maybe_unused]] const auto& scene_ref,
                        [[maybe_unused]] const auto& phase_ref,
                        auto&& emplace_fn)
  {
    const auto cell_start = std::chrono::steady_clock::now();
    const auto cur = active_cells.fetch_add(1, std::memory_order_relaxed) + 1;
    // Monotonically raise peak_active to max(peak_active, cur).
    int prev_peak = peak_active.load(std::memory_order_relaxed);
    while (cur > prev_peak
           && !peak_active.compare_exchange_weak(
               prev_peak, cur, std::memory_order_relaxed))
    {}

    const auto tid = std::hash<std::thread::id> {}(std::this_thread::get_id());
    {
      const std::scoped_lock lock(tid_mutex);
      worker_tids.insert(tid);
    }

    SPDLOG_TRACE("    Building LP scene_uid={} phase_uid={} tid={}",
                 scene_ref.uid(),
                 phase_ref.uid(),
                 tid);
    emplace_fn();

    const auto cell_elapsed =
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - cell_start)
            .count();
    total_cell_us.fetch_add(cell_elapsed, std::memory_order_relaxed);
    active_cells.fetch_sub(1, std::memory_order_relaxed);
    const auto done = cells_done.fetch_add(1, std::memory_order_relaxed) + 1;
    // First-cell marker: proves at least one cell has been built — in
    // the parallel modes, that at least one pool task has started
    // executing before the join loop blocks; in serial mode, that the
    // in-thread loop has made forward progress.
    if (done == 1) {
      SPDLOG_INFO("    First LP cell built on worker tid={} ({:.3f}s)",
                  tid,
                  static_cast<double>(cell_elapsed) / 1e6);
    }
  };

  if (build_mode == BuildMode::serial) {
    // ── Serial path ────────────────────────────────────────────────
    // No pool, no build_buf, no futures.  Directly emplace every cell
    // into its final `phase_systems_t` in the calling thread.  This is
    // the honest serial baseline — `--cpu-factor` is ignored.
    for (auto&& [scene_index, scene] : enumerate<SceneIndex>(scenes)) {
      auto& phase_systems = all_systems[scene_index];
      phase_systems.reserve(phases.size());
      for (const auto& phase : phases) {
        build_cell(scene,
                   phase,
                   [&]
                   {
                     phase_systems.emplace_back(
                         system, simulation, phase, scene, resolved_opts);
                   });
      }
      tighten_scene_phase_links(phase_systems, simulation);
    }
  } else if (build_mode == BuildMode::direct_parallel) {
    // ── Direct-parallel path ─────────────────────────────────────────
    // One jthread per hardware thread; cells are distributed via an
    // atomic counter.  No WorkPool, no scheduling mutex, no CPU/memory
    // monitoring — pure work-stealing with minimal synchronization.
    // Useful for benchmarking whether WorkPool overhead or malloc arena
    // contention is the dominant cost at high thread counts.
    using build_row_t = StrongIndexVector<PhaseIndex, std::optional<SystemLP>>;
    StrongIndexVector<SceneIndex, build_row_t> build_buf(scenes.size());
    for (auto& row : build_buf) {
      row.resize(phases.size());
    }

    const auto total_cells = scenes.size() * phases.size();
    std::atomic<std::size_t> next_cell {0};
    // A cell that throws must not escape its jthread (std::terminate):
    // keep the first exception, stop handing out cells, rethrow after the
    // join — the same contract as the pool modes' `get_all_futures`.
    std::atomic<bool> build_failed {false};
    std::exception_ptr first_error;
    std::mutex error_mutex;

    // LP assembly is pure CPU work — use physical cores as the base
    // (cpu_factor=1).  The build_cpu_factor can still scale it down
    // via --cpu-factor but is clamped to 1.0 max for raw threads.
    const auto effective_factor = std::min(build_cpu_factor, 1.0);
    const auto max_threads = static_cast<std::size_t>(
        std::max(1L, std::lround(effective_factor * physical_concurrency())));
    const auto n_threads = std::min(max_threads, total_cells);

    std::vector<std::jthread> workers;
    workers.reserve(n_threads);
    for (std::size_t t = 0; t < n_threads; ++t) {
      workers.emplace_back(
          [&]
          {
            while (!build_failed.load(std::memory_order_relaxed)) {
              const auto cell_id =
                  next_cell.fetch_add(1, std::memory_order_relaxed);
              if (cell_id >= total_cells) {
                break;
              }
              const auto si = SceneIndex {
                  static_cast<int>(cell_id / phases.size()),
              };
              const auto pi = PhaseIndex {
                  static_cast<int>(cell_id % phases.size()),
              };
              const auto& scene = scenes[si];
              const auto& phase = phases[pi];
              try {
                build_cell(
                    scene,
                    phase,
                    [&]
                    {
                      build_buf[si][pi].emplace(
                          system, simulation, phase, scene, resolved_opts);
                    });
              } catch (...) {
                const std::scoped_lock lock(error_mutex);
                if (!first_error) {
                  first_error = std::current_exception();
                }
                build_failed.store(true, std::memory_order_relaxed);
              }
            }
          });
    }
    // jthread destructor joins automatically.
    workers.clear();
    if (first_error) {
      std::rethrow_exception(first_error);
    }

    // Sequential merge + cross-phase link resolution.
    for (auto&& [scene_index, scene] : enumerate<SceneIndex>(scenes)) {
      PlanningLP::phase_systems_t phase_systems;
      phase_systems.reserve(phases.size());
      for (auto& slot : build_buf[scene_index]) {
        // `build_buf` is guaranteed populated by the build pool before
        // we reach this merge step — every slot must hold a value.  A
        // missing slot indicates a silent pool-task failure and is a
        // crash-worthy programmer bug.
        if (!slot.has_value()) {
          throw std::logic_error(
              "PlanningLP build pool left an empty phase slot");
        }
        phase_systems.emplace_back(std::move(*slot));
      }
      tighten_scene_phase_links(phase_systems, simulation);
      all_systems[scene_index] = std::move(phase_systems);
    }
  } else {
    // Shared build buffer for the full-parallel mode.  Declared BEFORE the
    // pool on purpose: if an exception unwinds this scope while build tasks
    // are still running, the pool's destructor must join its workers BEFORE
    // the buffer those tasks write into is destroyed (reverse declaration
    // order).  Empty (and unused) in scene-parallel mode.
    using build_row_t = StrongIndexVector<PhaseIndex, std::optional<SystemLP>>;
    StrongIndexVector<SceneIndex, build_row_t> build_buf;

    // Both WorkPool modes share the pool allocation.  The factory applies
    // the measured-baseline memory clamp + growth ceiling internally.
    auto pool = make_solver_work_pool(
        build_cpu_factor,
        /*cpu_threshold_override=*/0.0,
        /*scheduler_interval=*/std::chrono::milliseconds(50),
        /*memory_limit_mb=*/options.sddp_pool_memory_limit_mb(),
        /*pool_label=*/"PlanningLP initial build pool");

    if (build_mode == BuildMode::scene_parallel) {
      // ── Scene-parallel path (pre-00c605d7 behavior, current default) ──
      // One pool task per scene; each task builds its phases in order
      // into its own `phase_systems_t` and resolves cross-phase links
      // inside the worker — no shared build buffer, no post-merge
      // pass.  Writes go directly into `all_systems[scene_index]`,
      // which is safe because every task owns a distinct slot of the
      // pre-sized outer vector.
      std::vector<std::future<void>> futures;
      futures.reserve(scenes.size());
      for (auto&& [scene_index, scene] : enumerate<SceneIndex>(scenes)) {
        // `scene` rebinds on each iteration; capture by pointer so the
        // lambda sees its own stable reference.
        const auto* const scene_ptr = &scene;
        auto result = pool->submit(
            [&, scene_index, scene_ptr]
            {
              auto& phase_systems = all_systems[scene_index];
              phase_systems.reserve(phases.size());
              for (const auto& phase : phases) {
                build_cell(
                    *scene_ptr,
                    phase,
                    [&]
                    {
                      phase_systems.emplace_back(
                          system, simulation, phase, *scene_ptr, resolved_opts);
                    });
              }
              tighten_scene_phase_links(phase_systems, simulation);
            });
        if (!result.has_value()) {
          throw std::runtime_error(std::format(
              "Failed to submit scene {} to work pool", scene_index));
        }
        futures.push_back(std::move(*result));
      }
      SPDLOG_INFO(
          "  Submitted {} scene tasks to work pool, waiting for workers...",
          futures.size());
      // Join ALL scene tasks before letting the first failure propagate:
      // a mid-loop rethrow would unwind while sibling tasks still run.
      // Logs progress while the pool's gates hold tasks back (#1196).
      get_all_futures_logged(futures, *pool, "PlanningLP initial build pool");
    } else {
      // ── Full-parallel path (post-00c605d7, opt-in) ────────────────
      // One pool task per (scene, phase) cell.  Each task builds into a
      // pre-allocated slot in `build_buf` (declared above, before the
      // pool, for exception-path lifetime safety); a sequential merge
      // pass then moves cells into their final `phase_systems_t` and
      // runs `tighten_scene_phase_links` per scene.
      build_buf.resize(scenes.size());
      for (auto& row : build_buf) {
        row.resize(phases.size());
      }

      std::vector<std::future<void>> futures;
      futures.reserve(scenes.size() * phases.size());
      for (auto&& [scene_index, scene] : enumerate<SceneIndex>(scenes)) {
        for (auto&& [phase_index, phase] : enumerate<PhaseIndex>(phases)) {
          const auto* const phase_ptr = &phase;
          const auto* const scene_ptr = &scene;
          auto result = pool->submit(
              [&, scene_index, phase_index, phase_ptr, scene_ptr]
              {
                build_cell(*scene_ptr,
                           *phase_ptr,
                           [&]
                           {
                             build_buf[scene_index][phase_index].emplace(
                                 system,
                                 simulation,
                                 *phase_ptr,
                                 *scene_ptr,
                                 resolved_opts);
                           });
              });
          if (!result.has_value()) {
            throw std::runtime_error(
                std::format("Failed to submit scene {} phase {} to work pool",
                            scene_index,
                            phase_index));
          }
          futures.push_back(std::move(*result));
        }
      }
      SPDLOG_INFO(
          "  Submitted {} LP cells to work pool, waiting for workers...",
          futures.size());
      // Join ALL cell tasks before letting the first failure propagate —
      // an early rethrow would destroy `build_buf` (and the merge
      // invariants) while sibling tasks are still writing into it.
      // Logs progress while the pool's gates hold tasks back (#1196).
      get_all_futures_logged(futures, *pool, "PlanningLP initial build pool");

      // Sequentially merge cells into per-scene phase_systems_t and
      // resolve deferred cross-phase state-variable links.
      for (auto&& [scene_index, scene] : enumerate<SceneIndex>(scenes)) {
        PlanningLP::phase_systems_t phase_systems;
        phase_systems.reserve(phases.size());
        for (auto& slot : build_buf[scene_index]) {
          // See full-parallel merge above — same invariant.
          if (!slot.has_value()) {
            throw std::logic_error(
                "PlanningLP build pool left an empty phase slot");
          }
          phase_systems.emplace_back(std::move(*slot));
        }
        tighten_scene_phase_links(phase_systems, simulation);
        all_systems[scene_index] = std::move(phase_systems);
      }
    }
  }

  // One INFO line per user constraint whose terms were dropped as an
  // intentional implicit 0 (inactive element, zero capacity, …), summed
  // over every cell just built.
  simulation.log_dropped_term_summary();

  // INVARIANT: every element's ``add_to_lp`` is responsible for emitting
  // a valid LP on its own — no ``update_lp`` should be required to make
  // the freshly-built LP solvable / physically meaningful.  ``update_lp``
  // is a pure refinement that re-evaluates state-dependent coefficients
  // (e.g. volume-dependent production factors, discharge limits, flow
  // rights) using a previous solve's solution.  We therefore skip the
  // historical "initial update_lp pass" here: invoking it before any
  // solve would evaluate the curves of EVERY stage at the case ``eini``,
  // which is right only for the first stage of the horizon.  That stage
  // already gets its factor at ``eini`` at build time
  // (``ReservoirProductionFactorLP::add_to_lp``); the later ones keep the
  // ``mean_production_factor`` rates of ``TurbineLP::add_to_lp``.  The first
  // ``update_lp`` happens in the SDDP forward pass after the first
  // solve produces an optimal solution.

  const double elapsed = std::chrono::duration<double>(
                             std::chrono::steady_clock::now() - build_start)
                             .count();

  // Parallelism summary.  `parallelism` ≈ 1.0 means cells ran
  // effectively serialized through the pool (contention, global lock,
  // or max_threads≈1).  A value >> 1 means wall time was compressed by
  // concurrent execution.  `peak_parallel` is the highest number of
  // cells observed simultaneously in-flight, and `worker_threads` is
  // the count of distinct OS threads that actually executed a cell.
  const auto total_cpu_s =
      static_cast<double>(total_cell_us.load(std::memory_order_relaxed)) / 1e6;
  const auto n_workers = [&]
  {
    const std::scoped_lock lock(tid_mutex);
    return worker_tids.size();
  }();
  const auto parallelism = elapsed > 0.0 ? (total_cpu_s / elapsed) : 0.0;
  SPDLOG_INFO(
      "  Building LP done in {:.3f}s "
      "(mode={}, cells={}, peak_parallel={}, worker_threads={}, "
      "total_cell_cpu={:.3f}s, parallelism={:.2f}x)",
      elapsed,
      enum_name(build_mode),
      cells_done.load(std::memory_order_relaxed),
      peak_active.load(std::memory_order_relaxed),
      n_workers,
      total_cpu_s,
      parallelism);

  return all_systems;
}

bool PlanningLP::single_lp_cell() const noexcept
{
  // Monolithic has exactly one (scene, phase), in which case the
  // `_scene_0_phase_0` decoration is noise.  SDDP needs it to
  // disambiguate the many cells it dumps under one stem.
  std::size_t n_cells = 0;
  for (auto&& phase_systems : m_systems_) {
    n_cells += phase_systems.size();
    if (n_cells > 1) {
      return false;
    }
  }
  return n_cells == 1;
}

bool PlanningLP::write_cell_lp(const SystemLP& system,
                               const std::string& stem,
                               LpFileFormat format,
                               LpFormatFallback fallback,
                               bool requested_output,
                               bool single_cell) const
{
  // The codec of the model file (`lp_compression`; unset = the
  // process-wide default, zstd unless gtopt_main set another; `none`
  // keeps a plain file); compression happens inside write_lp, through
  // the file layer, so no raw model file is ever left on disk.
  const auto codec = std::string(options().lp_compression());
  const auto file_codec =
      codec.empty() ? fio::lp_file_codec() : fio::codec_from_name(codec);
  const auto result = single_cell
      ? system.linear_interface().write_lp(stem, format, fallback, file_codec)
      : system.write_lp(stem, format, fallback, file_codec);
  if (!result) {
    // A file-system failure of this requested output is an output
    // write failure (exit 7, like every result file); a backend that
    // cannot write the format stays a plain error.
    if (requested_output && result.error().code == ErrorCode::FileIOError) {
      record_output_write_failure(stem, result.error().message);
    } else {
      SPDLOG_ERROR("{}", result.error().message);
    }
    return false;
  }
  const std::string& written = *result;
  SPDLOG_INFO("LP model written to {}", written);

  // Optional sidecar describing the file just written (`.lp`/`.mps`,
  // possibly compressed).  A failure is reported, never fatal.
  if (const auto level = m_options_.lp_scales(); level != LpScalesLevel::none) {
    if (auto meta = write_lp_scales(system, written, level, codec)) {
      SPDLOG_INFO("LP scales written to {}", *meta);
    } else {
      SPDLOG_WARN("{}", meta.error().message);
    }
  }
  return true;
}

bool PlanningLP::write_lp(const std::string& filename,
                          LpFileFormat format,
                          LpFormatFallback fallback,
                          bool requested_output) const
{
  // Strip a trailing ".lp" / ".mps" so the filename we hand to the backend
  // (which always appends the extension) never produces
  // "name.lp_scene_0_phase_0.lp" when callers — and the gtopt CLI doc —
  // naturally write the extension.  A ".mps" extension selects MPS.
  const auto [stem, effective_format] = split_lp_file_target(filename, format);
  const bool single_cell = single_lp_cell();
  for (auto&& phase_systems : m_systems_) {
    for (auto&& system : phase_systems) {
      if (!write_cell_lp(system,
                         stem,
                         effective_format,
                         fallback,
                         requested_output,
                         single_cell))
      {
        return false;
      }
    }
  }
  return true;
}

bool PlanningLP::write_lp(const std::string& filename,
                          LpFileFormat format,
                          LpFormatFallback fallback,
                          bool requested_output)
{
  const auto [stem, effective_format] = split_lp_file_target(filename, format);
  const bool single_cell = single_lp_cell();
  for (auto&& phase_systems : m_systems_) {
    for (auto&& system : phase_systems) {
      // Under a non-`off` low_memory mode (the SDDP / cascade default)
      // the cell's backend is not loaded until its first use
      // (`defer_initial_load`): the `--lp-file` dump of a run that goes
      // on to solve (no `--lp-only`, hence no `build_all_lps_eagerly`)
      // dereferenced its null backend.  Build the cell from its snapshot
      // for the write, one cell at a time, and release the backend again
      // afterwards (the backend only: the collections stay as they
      // were), so the solve starts from the same released state as
      // without the dump.
      const bool was_released = system.linear_interface().is_backend_released();
      system.ensure_lp_built();
      const bool ok = write_cell_lp(system,
                                    stem,
                                    effective_format,
                                    fallback,
                                    requested_output,
                                    single_cell);
      if (was_released) {
        system.linear_interface().release_backend();
      }
      if (!ok) {
        return false;
      }
    }
  }
  return true;
}

void PlanningLP::release_cells()
{
  // Drop every SystemLP (and its LinearInterface/solver backend).
  // The inner StrongIndexVectors are destroyed first, then the outer
  // vector itself is cleared and shrunk so the capacity is returned
  // to the allocator.
  //
  // Per-cell destruction is independent and — under `compress` — does
  // real work: freeing the multi-MB flat-LP snapshot, the accumulated
  // cut rows, the col/row metadata and the LP-solver backend for each
  // of the (scene × phase) cells.  For 900+ cells a serial loop costs
  // several seconds at every cascade level boundary (measured ~4.4s on
  // plp/2_years).  Fan the destruction out across the solver work pool,
  // one task per scene, mirroring the scene-parallel build and the
  // post-init "backend-release pool" (`SDDPMethod::initialize_solver`).
  // Each task owns a distinct scene vector, so there is no sharing; the
  // solver was already reset by the caller before this point, so no
  // other thread touches `m_systems_`.
  const auto num_scenes = m_systems_.size();
  if (num_scenes > 1) {
    auto pool = make_solver_work_pool(
        /*cpu_factor=*/1.0,
        /*cpu_threshold_override=*/0.0,
        /*scheduler_interval=*/std::chrono::milliseconds(50),
        /*memory_limit_mb=*/m_options_.sddp_pool_memory_limit_mb(),
        /*pool_label=*/"PlanningLP release-cells pool");
    std::vector<std::future<void>> futures;
    futures.reserve(num_scenes);
    for (auto& phase_systems : m_systems_) {
      auto* const ps_ptr = &phase_systems;
      futures.push_back(submit_or_run_inline(*pool,
                                             [ps_ptr]
                                             {
                                               ps_ptr->clear();
                                               ps_ptr->shrink_to_fit();
                                             }));
    }
    // Join ALL release tasks before any failure propagates (tasks point
    // into member state, but the drain keeps error timing deterministic).
    get_all_futures(futures);
  } else {
    for (auto& phase_systems : m_systems_) {
      phase_systems.clear();
      phase_systems.shrink_to_fit();
    }
  }
  m_systems_.clear();
  m_systems_.shrink_to_fit();
}

void PlanningLP::drop_sim_snapshots() noexcept
{
  // Discard each cell's compressed flat-LP snapshot after SDDP
  // simulation Pass 1 converged.  Called by
  // `SDDPMethod::simulation_pass` under low_memory != off.
  //
  // The Phase-2a cache on each LinearInterface (col_sol / col_cost /
  // row_dual + scalars) carries everything `PlanningLP::write_out`
  // needs, and `rebuild_collections_if_needed()` re-flattens from the
  // live `System` element arrays — so the snapshot is no longer
  // required for any downstream step.
  for (auto& phase_systems : m_systems_) {
    for (auto& system : phase_systems) {
      system.linear_interface().clear_snapshot();
    }
  }
}

void PlanningLP::build_all_lps_eagerly()
{
  const auto num_scenes = m_systems_.size();
  if (num_scenes == 0) {
    return;
  }
  const auto num_phases = m_systems_.front().size();
  if (num_phases == 0) {
    return;
  }

  // Parallel dispatch: one task per (scene, phase) cell.  Each task
  // drives `ensure_lp_built()`, which is mode-agnostic — rebuild
  // invokes the callback (flatten + load_flat), compress reloads from
  // snapshot, off is a no-op.  Independent across cells (no shared
  // state) so we can fan out to the full thread budget.
  const auto build_start = std::chrono::steady_clock::now();
  SPDLOG_INFO(
      "  Eager LP build: {} scene(s) × {} phase(s)", num_scenes, num_phases);

  auto pool = make_solver_work_pool(
      /*cpu_factor=*/1.0,
      /*cpu_threshold_override=*/0.0,
      /*scheduler_interval=*/std::chrono::milliseconds(50),
      /*memory_limit_mb=*/m_options_.sddp_pool_memory_limit_mb(),
      /*pool_label=*/"PlanningLP eager build pool");
  std::vector<std::future<void>> futures;
  futures.reserve(num_scenes * num_phases);
  for (auto& phase_systems : m_systems_) {
    for (auto& sys : phase_systems) {
      auto* const sys_ptr = &sys;
      futures.push_back(submit_or_run_inline(
          *pool, [sys_ptr] { sys_ptr->ensure_lp_built(); }));
    }
  }
  // Join ALL eager-build tasks before the first failure propagates.
  get_all_futures(futures);
  const double elapsed = std::chrono::duration<double>(
                             std::chrono::steady_clock::now() - build_start)
                             .count();
  SPDLOG_INFO("  Eager LP build done in {:.3f}s", elapsed);
  log_lp_memory_breakdown("post-eager-build");
}

PlanningLP::~PlanningLP() noexcept = default;

bool PlanningLP::lp_memory_logging_enabled() noexcept
{
  return std::getenv("GTOPT_LOG_LP_MEMORY") != nullptr;
}

auto PlanningLP::lp_memory_breakdown(const LpMemoryExtras& extras) const
    -> LpMemoryBreakdown
{
  LpMemoryBreakdown b;
  std::vector<SystemLP::CollectionBytes> by_type;
  const auto& sim = simulation();
  for (const auto& phase_systems : m_systems_) {
    for (const auto& sys : phase_systems) {
      ++b.cells;
      b.fingerprint += sys.fingerprint_bytes();
      for (const auto& item : sys.resident_collection_bytes()) {
        b.collections += item.bytes;
        const auto it = std::ranges::find(
            by_type, item.name, &SystemLP::CollectionBytes::name);
        if (it == by_type.end()) {
          by_type.push_back(item);
        } else {
          it->count += item.count;
          it->bytes += item.bytes;
        }
      }
      // Each cell's own state-variable map (the forward registry).
      const auto& svars = sim.state_variables(
          sys.scene().index(), sys.phase().index(), sys.kind());
      for (const auto& [key, svar] : svars) {
        b.state_vars += sizeof(key) + sizeof(svar)
            + (svar.dependent_variables().size()
               * sizeof(StateVariable::DependentVariable));
      }
      if (sys.collections_resident()) {
        ++b.cells_collections_resident;
      }
      const auto d = sys.linear_interface().diag_resident_bytes();
      b.compressed_lp += d.compressed_bytes;
      b.solution_cache += d.cache_bytes;
      b.cache_bounds += d.cache_bounds_bytes;
      b.scales += d.scale_bytes;
      b.labels += d.label_bytes;
      b.flat_lp += d.flat_bytes;
      b.replay += d.replay_bytes;
      b.active_cuts += d.active_cuts;
      b.cells_flat_resident += d.flat_resident ? 1U : 0U;
      b.cells_backend_live += d.backend_live ? 1U : 0U;
      if (sys.aperture_state_freed()) {
        ++b.cells_aperture_packed;
        b.aperture_state += sys.aperture_state().ram_bytes;
      } else if (sys.collections_resident()) {
        b.aperture_state += sys.aperture_resident_bytes();
      }
    }
  }
  std::ranges::sort(
      by_type, std::ranges::greater {}, &SystemLP::CollectionBytes::bytes);
  b.collection_types = std::move(by_type);
  b.bases = extras.bases;
  b.bases_raw = extras.bases_raw;
  b.aperture_data = extras.aperture_data;
  return b;
}

void PlanningLP::log_lp_memory_breakdown(std::string_view label,
                                         const LpMemoryExtras& extras) const
{
  // Opt-in only — keep normal runs silent and allocation-free.
  if (!lp_memory_logging_enabled()) {
    return;
  }
  const auto b = lp_memory_breakdown(extras);
  const double rss_mb =
      MemoryMonitor::get_system_memory_snapshot().process_rss_mb;
  constexpr double kMiB = 1024.0 * 1024.0;
  const auto mb = [](std::uint64_t bytes)
  { return static_cast<double>(bytes) / kMiB; };
  const auto per_cell_kb = [&b](std::uint64_t bytes)
  {
    return b.cells > 0
        ? static_cast<double>(bytes) / 1024.0 / static_cast<double>(b.cells)
        : 0.0;
  };
  const double accounted_mb = mb(b.accounted());
  const double unaccounted_mb = rss_mb - accounted_mb;
  SPDLOG_INFO(
      "LP-MEM [{}]: cells={} (collections_resident={}, flat_resident={}, "
      "aperture_packed={}, backend_live={}); accounted={:.0f} MB vs process "
      "RSS={:.0f} MB → unaccounted (solver backends, input, allocator)="
      "{:.0f} MB ({:.0f} KB/cell)",
      label,
      b.cells,
      b.cells_collections_resident,
      b.cells_flat_resident,
      b.cells_aperture_packed,
      b.cells_backend_live,
      accounted_mb,
      rss_mb,
      unaccounted_mb,
      b.cells > 0 ? unaccounted_mb * 1024.0 / static_cast<double>(b.cells)
                  : 0.0);
  std::array<std::pair<std::string_view, std::uint64_t>, 13> items {{
      {"compressed_lp", b.compressed_lp},
      {"solution_cache", b.solution_cache},
      {"cache_bounds", b.cache_bounds},
      {"scales", b.scales},
      {"labels", b.labels},
      {"aperture_state", b.aperture_state},
      {"flat_lp", b.flat_lp},
      {"replay", b.replay},
      {"collections", b.collections},
      {"state_vars", b.state_vars},
      {"fingerprint", b.fingerprint},
      {"bases", b.bases},
      {"aperture_data", b.aperture_data},
  }};
  // Largest first: the top items are what to look at.
  std::ranges::stable_sort(items,
                           std::ranges::greater {},
                           &std::pair<std::string_view, std::uint64_t>::second);
  for (const auto& [name, bytes] : items) {
    SPDLOG_INFO("LP-MEM [{}]:   {:<15} {:>9.1f} MB  {:>8.1f} KB/cell",
                label,
                name,
                mb(bytes),
                per_cell_kb(bytes));
  }
  SPDLOG_INFO(
      "LP-MEM [{}]:   active_cuts={}  bases as plain Basis would be "
      "{:.1f} MB",
      label,
      b.active_cuts,
      mb(b.bases_raw));
  constexpr std::size_t kTopTypes = 8;
  for (const auto& t : b.collection_types | std::views::take(kTopTypes)) {
    SPDLOG_INFO(
        "LP-MEM [{}]:     collection {:<24} {:>9.1f} MB  {:>8.1f} KB/cell  "
        "({} elements)",
        label,
        t.name,
        mb(t.bytes),
        per_cell_kb(t.bytes),
        t.count);
  }
}

void PlanningLP::retire_cell(SystemLP& system)
{
  // End-of-life drop: the flat-LP snapshot, the collections, the replay
  // journal and the cached primal / dual (see the fast paths below and
  // `SystemLP::drop_for_write_out_done`).
  system.linear_interface().clear_snapshot();
  system.drop_for_write_out_done();
}

void PlanningLP::write_out_cell(SystemLP& system,
                                OutputSceneSink* sink,
                                bool retire)
{
  // `per_scene` layout: mark the cell done on EVERY path (written,
  // skipped, already written, or an exception), so the scene's later
  // phases are never held back waiting for this one.
  const auto scene_uid = Uid {system.scene().uid()};
  const auto phase_uid = Uid {system.phase().uid()};
  const ScopeExit cell_done {[sink, scene_uid, phase_uid] noexcept
                             {
                               if (sink == nullptr) {
                                 return;
                               }
                               try {
                                 sink->cell_done(scene_uid, phase_uid);
                               } catch (const std::exception& ex) {
                                 SPDLOG_CRITICAL(
                                     "write_out: scene {} phase {}: {}",
                                     scene_uid,
                                     phase_uid,
                                     ex.what());
                               }
                             }};
  // Fast path 0: the sim pass flagged this cell as belonging to a
  // scene it declared infeasible (no valid primal/dual).  Skip —
  // rehydrate + re-solve would just reproduce the same failure and
  // write garbage.
  if (system.output_skipped()) {
    return;
  }
  // Fast path A: sim-pass cells already wrote output — skip
  // ensure_lp_built entirely so we don't needlessly rehydrate the
  // backend just to find m_output_written_ == true.
  //
  // Drop the per-cell flat-LP snapshot here: the sim-pass write_out
  // path doesn't drop it, and PlanningLP::resolve() is the last
  // LP-touching step in the run, so no future caller will
  // reconstruct.  Idempotent (the snapshot was already dropped by
  // the sim-pass mid-run hook in
  // `sddp_iteration.cpp::run_scene_simulation` cleanup).
  if (system.output_written()) {
    // End-of-life drop: collections + replay journal + cached
    // primal/dual.  See `SystemLP::drop_for_write_out_done` doc.
    // Largest single saving on recovery hot-starts that loaded
    // tens of thousands of cuts into `m_replay_` — those records
    // never replay again past write_out.
    if (retire) {
      retire_cell(system);
    }
    return;
  }
  // Fast path B: under any non-`off` low_memory mode, Phase 2a
  // cached the solution vectors at release time and
  // `SystemLP::write_out` repopulates XLP col indices via a
  // throw-away flatten (`rebuild_collections_if_needed()`).  That
  // combo lets us emit without the expensive
  // `reconstruct_backend` → re-solve round-trip.  Both compress and
  // rebuild hit this path now — `rebuild_collections_if_needed`
  // handles both modes uniformly.
  const auto& li = system.linear_interface();
  if (system.low_memory_mode() != LowMemoryMode::off && li.is_backend_released()
      && li.is_optimal())
  {
    system.write_out(sink);
    // Drop XLP collections rebuilt inside — the LinearInterface is
    // already released so this is a no-op on the backend side.
    system.release_backend();
    // Opportunity A — drop the compressed flat-LP snapshot now that
    // the cell's parquet output is written.  `PlanningLP::resolve()`
    // is the last LP-touching step in the run, so no future caller
    // will reconstruct this cell.  At ~3-5 MB compressed × 816 cells
    // on Juan-scale this frees ~3-4 GB of RSS just before the writer
    // thread exits.  Safe because the only remaining consumers
    // (status JSON, post-resolve aggregations) read cached scalars
    // from `m_cache_`, not the flat-LP snapshot.
    // End-of-life drop — see comment on the fast-path-A clone above.
    // `retire = false` (the probe cell of a `per_scene` write-out) keeps
    // it, so the cell can still be written again as `per_phase`.
    if (retire) {
      retire_cell(system);
    }
    return;
  }
  system.ensure_lp_built();
  system.write_out(sink);
  system.release_backend();
  if (retire) {
    retire_cell(system);
  }
}

void PlanningLP::set_output_delegate(
    std::unique_ptr<PlanningLP> delegate) noexcept
{
  m_output_delegate_ = std::move(delegate);
}

namespace
{

/// A second stop signal (fast stop) skips the cells not written yet:
/// every file already open is still finished and closed.
[[nodiscard]] bool planning_write_out_fast_stop() noexcept
{
  return ProcessControl::instance().fast_stop_requested();
}

}  // namespace

void PlanningLP::write_out_cells_per_phase(std::vector<SystemLP*>& cells,
                                           std::atomic<bool>& interrupted)
{
  // Hybrid chunked cell-parallel write (mirrors `aperture_chunk_size`).
  //
  // One task per CELL would spread `num_cells` write_outs across the pool
  // — but the parallelism is then capped by whatever dispatches first, and
  // on low-scene cases the scene-parallel sim write left cores idle.  Here
  // we flatten ALL (scene, phase) cells and hand each pool task a
  // contiguous CHUNK to process serially (rebuild → write → drop per
  // cell).  Because each task drops every cell as soon as it is written,
  // at most ~one cell per concurrently-running task is resident, so the
  // memory ceiling is ~`num_running_tasks × per-cell` regardless of how
  // many scenes there are.
  //
  // Chunk size is a GLOBAL estimate: `num_cells / cores / 4`.  Dividing by
  // cores spreads the work evenly; the extra `/4` makes ~4× as many tasks
  // as cores so a slow cell can't leave a core idle while its neighbours
  // finish (load balancing) — and keeps each task's serial run short
  // enough that the resident set stays bounded.  Floor of 1 cell/chunk.
  const auto cores = std::max<std::size_t>(
      1, static_cast<std::size_t>(physical_concurrency()));
  const std::size_t total_cells = cells.size();
  const std::size_t write_chunk =
      std::max<std::size_t>(1, total_cells / cores / 4);
  SPDLOG_INFO(
      "  write_out per_phase: {} cells in chunks of {} ({} task(s)), {} "
      "cores",
      total_cells,
      write_chunk,
      (total_cells + write_chunk - 1) / write_chunk,
      cores);

  // The pool is created AFTER `cells` on purpose: chunk tasks capture
  // `&cells`, and on an exception path the pool destructor must join
  // its workers BEFORE the vector they index into is destroyed
  // (reverse declaration order).
  auto pool = make_solver_work_pool(
      /*cpu_factor=*/1.0,
      /*cpu_threshold_override=*/0.0,
      /*scheduler_interval=*/std::chrono::milliseconds(50),
      /*memory_limit_mb=*/m_options_.sddp_pool_memory_limit_mb(),
      /*pool_label=*/"PlanningLP write_out pool");

  std::vector<std::future<void>> futures;
  futures.reserve((total_cells + write_chunk - 1) / write_chunk);

  const auto run_chunk =
      [&cells, &interrupted](std::size_t start, std::size_t end)
  {
    for (std::size_t i = start; i < end; ++i) {
      if (planning_write_out_fast_stop()) {
        interrupted.store(true);
        return;
      }
      PlanningLP::write_out_cell(*cells[i]);
    }
  };
  for (std::size_t start = 0; start < total_cells; start += write_chunk) {
    const auto end = std::min(total_cells, start + write_chunk);
    auto result = pool->submit(
        [&run_chunk, start, end] { run_chunk(start, end); },
        {
            .priority = TaskPriority::Low,
            .name = as_label("write_out_chunk", "start", start, "end", end),
        });
    if (result.has_value()) {
      futures.push_back(std::move(*result));
    } else {
      // Synchronous fallback preserves parity if the pool refuses the
      // task (e.g. memory-limit throttling raised mid-run).
      SPDLOG_WARN(
          "Failed to submit write_out chunk [{}, {}), running synchronously",
          start,
          end);
      run_chunk(start, end);
    }
  }

  // Join ALL chunk tasks before the first failure propagates — an early
  // rethrow would unwind while sibling chunks still read `cells`.
  get_all_futures(futures);
}

bool PlanningLP::write_out_cells_per_scene(std::atomic<bool>& interrupted)
{
  // `output_partition = per_scene`: one file per (stream, scene), one row
  // group per phase, written in phase order by `OutputSceneSink`.
  //
  // Dispatch: SCENE-major, one pool task per cell, fed by THIS thread (not
  // a pool worker), which waits whenever `cap` cells are pending
  // (dispatched and not yet fully written).  That bounds
  //   * the queued tables: at most `cap` cells' worth in memory, and
  //   * the files open at once: a scene's files open at its first written
  //     phase and close after its last, so at most min(scenes, cap + 1)
  //     scenes x streams are open.
  // Pool workers never wait: a worker finishing a cell writes every file
  // of the scene that can advance and that no other thread is writing
  // (ordering is per FILE), and at the cap it also writes what any scene
  // can write instead of returning idle.
  const auto num_scenes = std::ssize(m_systems_);
  const auto num_phases = std::ssize(m_systems_.front());
  std::vector<SystemLP*> cells;
  cells.reserve(static_cast<std::size_t>(num_scenes)
                * static_cast<std::size_t>(num_phases));
  for (auto& phase_systems : m_systems_) {
    for (auto& system : phase_systems) {
      cells.push_back(&system);
    }
  }

  std::vector<Uid> phase_uids;
  phase_uids.reserve(static_cast<std::size_t>(num_phases));
  for (const auto& system : m_systems_.front()) {
    phase_uids.push_back(Uid {system.phase().uid()});
  }
  std::unordered_map<Uid, std::vector<Uid>> expansion;
  auto scene_slots = static_cast<std::size_t>(num_scenes);
  const auto& merge =
      m_systems_.front().front().system_context().simulation().scene_merge();
  if (merge.has_value()) {
    auto& originals = expansion[merge->merged_scene.uid];
    for (const auto& scene : merge->original_scenes) {
      originals.push_back(scene.uid);
    }
    scene_slots += originals.size() - 1;
  }

  const auto cores = std::max<std::size_t>(
      1, static_cast<std::size_t>(physical_concurrency()));
  const auto configured =
      static_cast<std::size_t>(m_options_.output_buffer_cells());
  const std::size_t cap = configured > 0
      ? configured
      : static_cast<std::size_t>(
            PlanningOptionsLP::default_output_buffer_cells);
  const std::size_t max_expansion = expansion.empty()
      ? std::size_t {1}
      : std::ranges::max(
            expansion | std::views::values
            | std::views::transform([](const auto& v) { return v.size(); }));

  // Probe (#831): the first and the last phase of the first
  // scene with output are written into a HELD sink (queued, no file
  // opened) to learn how many streams one scene writes -- the last phase
  // often adds streams (terminal / future-cost fields).  With the
  // open-file budget that decides whether this run can keep its files
  // open; when it cannot, the run falls back to `per_phase` and the probe
  // cells, kept alive (`retire = false`), are written again in that
  // layout.  Skipped cells (no valid solution) write nothing and are
  // never probes.  The probes run as pool tasks; with
  // `output_probe_overlap` the first cells of the run go out with them
  // (CEN 2y: two serial probe cells were 1.3 s of a 5.8 s write-out).
  std::vector<std::uint8_t> skipped;
  skipped.reserve(cells.size());
  for (const auto* c : cells) {
    skipped.push_back(c->output_skipped() ? 1 : 0);
  }
  const auto probes =
      per_scene_probe_cells(skipped, static_cast<std::size_t>(num_phases));
  auto sink = std::make_unique<OutputSceneSink>(
      std::string {m_options_.output_format()},
      std::string {m_options_.output_compression()},
      phase_uids,
      std::move(expansion),
      /*hold=*/true,
      m_options_.output_encoding());

  auto pool = make_solver_work_pool(
      /*cpu_factor=*/1.0,
      /*cpu_threshold_override=*/0.0,
      /*scheduler_interval=*/std::chrono::milliseconds(50),
      /*memory_limit_mb=*/m_options_.sddp_pool_memory_limit_mb(),
      /*pool_label=*/"PlanningLP write_out pool");
  std::vector<std::future<void>> futures;
  futures.reserve(cells.size());
  if (m_options_.output_flush_parallel()) {
    // Ready files are written by pool tasks, one per file, ahead of the
    // queued cells (smaller priority_key) and past the CPU gate: they are
    // short, free the queued tables, and are the tail of the write-out.
    sink->set_flush_executor(
        [pool_ptr = pool.get()](std::function<void()> job)
        {
          return pool_ptr
              ->submit(std::move(job),
                       {
                           .priority = TaskPriority::Medium,
                           .priority_key = -1,
                           .gate_bypass = true,
                           .name = std::string {"write_out_flush"},
                       })
              .has_value();
        });
  }
  // Every flush job has run once the sink is finished or discarded; the
  // executor must not outlive the pool in any case.
  const ScopeExit drop_executor {
      [&sink] noexcept
      {
        try {
          sink->set_flush_executor({});
        } catch (...) {  // NOLINT(bugprone-empty-catch)
        }
      }};

  // Cells written into the held sink before the layout is decided: the
  // probes, plus -- with `output_probe_overlap` (default) -- the first
  // cells of the scene-major order, so the pool rebuilds them while the
  // probes run instead of idling behind two serial probe cells.  None of
  // them is retired before the decision: on a fallback every one is
  // written again as per_phase.
  std::vector<std::size_t> early {probes.begin(), probes.end()};
  // A fast stop already requested dispatches nothing beyond the probes.
  if (m_options_.output_probe_overlap() && !probes.empty()
      && !planning_write_out_fast_stop())
  {
    const auto extra = std::min(cap, cores);
    for (std::size_t i = 0;
         i < cells.size() && early.size() < probes.size() + extra;
         ++i)
    {
      if (!std::ranges::contains(probes, i)) {
        early.push_back(i);
      }
    }
  }
  enum class ProbeDecision : std::uint8_t
  {
    undecided,
    per_scene,
    fallback,
  };
  struct EarlyState
  {
    std::mutex mutex;
    ProbeDecision layout {ProbeDecision::undecided};
    std::vector<SystemLP*> to_retire;
  } early_state;
  auto* const early_ptr = &early_state;
  auto* const held_sink = sink.get();
  // Written into the held sink; retired once per_scene is decided (now,
  // or by the dispatcher when it decides), never on a fallback.
  const auto run_early = [held_sink, early_ptr](SystemLP* cell)
  {
    PlanningLP::write_out_cell(*cell, held_sink, /*retire=*/false);
    if (cell->output_skipped()) {
      return;  // nothing to retire (as in write_out_cell)
    }
    {
      const std::scoped_lock lock {early_ptr->mutex};
      if (early_ptr->layout == ProbeDecision::undecided) {
        early_ptr->to_retire.push_back(cell);
        return;
      }
      if (early_ptr->layout == ProbeDecision::fallback) {
        return;
      }
    }
    PlanningLP::retire_cell(*cell);
  };
  std::vector<std::future<void>> probe_futures;
  const auto join_early = [&probe_futures, &futures] noexcept
  {
    try {
      get_all_futures(probe_futures);
    } catch (...) {  // NOLINT(bugprone-empty-catch): rethrown by the caller
    }
    try {
      get_all_futures(futures);
    } catch (...) {  // NOLINT(bugprone-empty-catch): rethrown by the caller
    }
  };
  try {
    for (const auto k : early) {
      auto* const cell = cells[k];
      sink->begin_cell(Uid {cell->scene().uid()}, Uid {cell->phase().uid()});
      const bool probe = std::ranges::contains(probes, k);
      auto result = pool->submit(
          [&run_early, cell] { run_early(cell); },
          {
              .priority = probe ? TaskPriority::High : TaskPriority::Low,
              .name = as_label(
                  probe ? "write_out_probe" : "write_out_cell", "index", k),
          });
      if (!result.has_value()) {
        run_early(cell);
      } else if (probe) {
        probe_futures.push_back(std::move(*result));
      } else {
        futures.push_back(std::move(*result));
      }
    }
    get_all_futures(probe_futures);
  } catch (...) {
    {
      const std::scoped_lock lock {early_state.mutex};
      early_state.layout = ProbeDecision::fallback;
    }
    join_early();
    sink->discard();
    throw;
  }
  const auto streams = sink->max_streams_per_scene();
  // A merged cell writes every original scene of its LP scene at once.
  const auto budget =
      per_scene_fd_budget(streams, scene_slots, cap, max_expansion);
  const auto needed = budget.needed;
  const auto open_scenes = budget.open_scenes;
  constexpr auto reserved_fds = per_scene_reserved_fds;
  if (const auto limits = platform::open_file_limits();
      limits.has_value() && needed > limits->soft)
  {
    SPDLOG_WARN(
        "  write_out: output_partition = per_scene would keep up to {} "
        "files open ({} stream(s) + margin x {} scene(s) + {} reserved) but "
        "the open-file limit is {} (hard {}): writing this run as per_phase. "
        " Raise `ulimit -n` or lower output_buffer_cells to keep per_scene",
        needed - reserved_fds,
        streams,
        open_scenes,
        reserved_fds,
        limits->soft,
        limits->hard);
    {
      const std::scoped_lock lock {early_state.mutex};
      early_state.layout = ProbeDecision::fallback;
    }
    // No early cell is retired: per_phase writes them all again.  Every
    // early task is joined before the sink goes; a task's error
    // propagates after that.
    const ScopeExit drop {[&sink] noexcept { sink->discard(); }};
    get_all_futures(futures);
    for (const auto k : early) {
      cells[k]->clear_output_written();
    }
    return false;
  }
  SPDLOG_INFO(
      "  write_out per_scene: {} cells, scene-major, at most {} pending "
      "(output_buffer_cells{}), {} stream(s) per scene, {} cores, {} cell(s) "
      "dispatched with the probe",
      cells.size(),
      cap,
      configured > 0 ? "" : " auto",
      streams,
      cores,
      early.size() - probes.size());
  std::vector<SystemLP*> written_early;
  {
    const std::scoped_lock lock {early_state.mutex};
    early_state.layout = ProbeDecision::per_scene;
    written_early.swap(early_state.to_retire);
  }
  // The dispatcher goes straight on to the remaining cells: the queued
  // backlog of the early cells and their retirement are pool tasks, ahead
  // of the cells (priority_key -1).  Retiring ~cores cells here, one after
  // the other, kept the pool without new cells for ~1 s (CEN 2y, 40
  // early cells: no cell finished between 0.5 s and 1.8 s of the pool).
  sink->release(/*drain=*/false);
  const auto submit_first = [&pool, &futures](auto job, const char* name)
  {
    auto result = pool->submit(job,
                               {
                                   .priority = TaskPriority::Medium,
                                   .priority_key = -1,
                                   .name = std::string {name},
                               });
    if (result.has_value()) {
      futures.push_back(std::move(*result));
    } else {
      job();
    }
  };
  submit_first([sink_raw = sink.get()] { sink_raw->drain(); },
               "write_out_release");
  for (auto* const cell : written_early) {
    submit_first([cell] { retire_cell(*cell); }, "write_out_retire");
  }
  // A probe cell stays pending until every earlier phase of its scene is
  // written (the last-phase probe always; the first one too when cells
  // before it had no output and are not dispatched yet).  The cap leaves
  // room for them, or a small cap would wait forever on a phase the
  // dispatcher has not sent yet.  Progress: when the dispatcher waits,
  // `cap` other cells are pending, and the earliest of them has every
  // earlier phase of its scene done (cells go out scene-major).
  // The other early cells are the first of the scene-major order (at most
  // `cap`), so only the probes count beyond the cap.
  const std::size_t dispatch_cap = cap + (probes.size() * max_expansion);

  auto* const sink_ptr = sink.get();
  const auto run_cell = [sink_ptr, cap](SystemLP* cell)
  {
    PlanningLP::write_out_cell(*cell, sink_ptr);
    if (sink_ptr->pending_cells() >= cap) {
      sink_ptr->drain();  // at the cap: help write instead of producing
    }
  };
  try {
    for (std::size_t i = 0; i < cells.size(); ++i) {
      if (std::ranges::contains(early, i)) {
        continue;  // already dispatched
      }
      if (planning_write_out_fast_stop()) {
        interrupted.store(true);
        break;
      }
      sink->wait_for_room(dispatch_cap);
      auto* const cell = cells[i];
      sink->begin_cell(Uid {cell->scene().uid()}, Uid {cell->phase().uid()});
      auto result =
          pool->submit([&run_cell, cell] { run_cell(cell); },
                       {
                           .priority = TaskPriority::Low,
                           .name = as_label("write_out_cell", "index", i),
                       });
      if (result.has_value()) {
        futures.push_back(std::move(*result));
      } else {
        SPDLOG_WARN("Failed to submit write_out cell {}, running synchronously",
                    i);
        run_cell(cell);
      }
    }
    // Join ALL tasks before the first failure propagates — an early
    // rethrow would unwind while sibling tasks still use the sink.
    get_all_futures(futures);
  } catch (...) {
    // Join every task still using the sink; the first error is the one
    // already propagating.
    try {
      get_all_futures(futures);
    } catch (...) {  // NOLINT(bugprone-empty-catch): already propagating
    }
    sink->finish();
    throw;
  }
  sink->finish();
  const auto st = sink->stats();
  SPDLOG_INFO(
      "  write_out per_scene: {} file(s), {} phase table(s) in {} row "
      "group(s); peak {} cell(s) pending (cap {}), {} buffered out of "
      "order, {} file(s) open, {} written in parallel ({} flush task(s)); "
      "dispatcher waited {} time(s), {:.3f}s; {} error(s), {} partial "
      "file(s)",
      st.files,
      st.row_groups,
      st.file_row_groups,
      st.max_pending_cells,
      cap,
      st.max_buffered_cells,
      st.max_open_files,
      st.max_parallel_writes,
      st.flush_tasks,
      st.wait_blocks,
      st.wait_seconds,
      st.errors,
      st.partial_files);
  SPDLOG_INFO(
      "  write_out per_scene timing (thread-seconds): open {:.3f}s, encode "
      "{:.3f}s, close {:.3f}s; tables queued {:.3f}s total, {:.3f}s max; "
      "finish (tail) {:.3f}s wall; open row groups peak {} row(s), {:.1f} "
      "MiB (row groups of >= {} rows)",
      st.open_seconds,
      st.encode_seconds,
      st.close_seconds,
      st.queue_seconds,
      st.max_queue_seconds,
      st.finish_seconds,
      st.max_row_group_buffer_rows,
      static_cast<double>(st.max_row_group_buffer_bytes) / (1024.0 * 1024.0),
      m_options_.output_row_group_rows());
  if (st.errors > 0) {
    // Each failure was recorded (output_write_status) and logged at
    // error level where it happened; the run ends with exit code 7.
    SPDLOG_ERROR(
        "  write_out per_scene: {} write error(s), {} failed stream(s), {} "
        "table(s) not written — the output is incomplete",
        st.errors,
        st.failed_streams,
        st.dropped_tables);
  }
  return true;
}

// `write_out` calls its delegate's `write_out` (see below); clang-tidy
// flags that as a recursive call chain.  `set_output_delegate` is
// only called by cascade with an owned LP that itself has no delegate
// installed, so the recursion depth is at most 1 — but the invariant
// is not expressible in the type system.  Suppress at the function
// level since the warning is attached to the whole function, not the
// specific call.
void PlanningLP::write_out()
{
  // Cascade hand-off: when a non-level-0 cascade pass transferred
  // ownership of the final-level LP here (see
  // `CascadePlanningMethod::solve`), our own `m_systems_` is empty
  // (released at the level 0→1 cleanup) and the delegate holds the
  // populated grid.  Forward the call so `solution.csv` + element
  // parquets come from the level that actually solved.
  if (m_output_delegate_) {
    m_output_delegate_->write_out();
    return;
  }

  const auto num_scenes = std::ssize(m_systems_);
  const auto num_phases =
      num_scenes > 0 ? std::ssize(m_systems_.front()) : std::ptrdiff_t {0};
  SPDLOG_INFO(
      "  Writing output: {} scene(s) × {} phase(s)", num_scenes, num_phases);

  // Solution invariance across low-memory modes: the SDDP simulation
  // forward pass calls `system.write_out()` itself, right before
  // `release_backend()`, so every cell it solves is emitted while the
  // backend still holds the real primal/dual vectors.  `SystemLP`
  // guards against double-emit via `m_output_written_`, so the per-cell
  // call below is a fast no-op for sim-pass cells.  The only cells it
  // actually processes are the ones not written by the simulation pass
  // — monolithic cells, cascade levels that skipped sim emission, or
  // SDDP cells whose simulation solve fell into the elastic branch.
  //
  // Parallelism: every cell is written by a pool task (`per_phase`:
  // chunks of consecutive cells, `write_out_cells_per_phase`; `per_scene`:
  // one task per cell fed scene-major under a pending-cell cap,
  // `write_out_cells_per_scene`).  Memory: each concurrent cell peaks at
  // one flat-LP worth of XLP wrappers under compress (fast-path does a
  // single flatten) or zero extra under off (backend was never released).
  //
  // cpu_factor=1.0 (NOT the SDDP pool's 4.0) is deliberate.  Arrow's
  // default memory pool and parquet encoders are not lock-free; more
  // threads in flight cause pathological contention (observed on
  // a large hydrothermal case: 80 threads → oc.write 60 s per cell; 40 threads
  // was better, but 20 threads should reduce contention further while still
  // using every physical core). Forward `--memory-limit` through the same path
  // as every other pool so the 60 GB RSS cap is honoured during write_out.
  //
  // History on cpu_factor (measured on 2-year case, Release build,
  // gtopt_28 vs gtopt_29):
  //   * 1.0 → per-cell wall 611 ms, write_out wall 27.5 s
  //   * 1.5 → per-cell wall 1319 ms, write_out wall 50.6 s (2.16×
  //     SLOWER per cell despite avg per-task CPU climbing from 55 %
  //     → 95 %).  The extra concurrency hits the Arrow memory-pool /
  //     parquet encoder contention noted in the 2026-05-12 comment
  //     above on a large hydrothermal case and dominates the marginal
  //     parallelism gain.  Confirmed that 1.0 is the sweet spot for this code
  //     path: the per-task CPU "headroom" at 1.0 is I/O wait that
  //     the parquet encoder uses internally — adding more pool
  //     threads on top just queues them on Arrow's locks.
  m_output_interrupted_ = false;
  m_output_partition_effective_ = OutputPartition::per_scene;
  const auto removed_before = other_layout_leaves_removed();
  std::atomic<bool> interrupted {false};
  const bool per_scene =
      m_options_.output_partition() == OutputPartition::per_scene
      && num_scenes > 0 && num_phases > 0;
  if (!per_scene || !write_out_cells_per_scene(interrupted)) {
    m_output_partition_effective_ = OutputPartition::per_phase;
    std::vector<SystemLP*> cells;
    cells.reserve(static_cast<std::size_t>(num_scenes)
                  * static_cast<std::size_t>(num_phases));
    for (auto& phase_systems : m_systems_) {
      for (auto& system : phase_systems) {
        cells.push_back(&system);
      }
    }
    write_out_cells_per_phase(cells, interrupted);
  }
  if (interrupted.load()) {
    m_output_interrupted_ = true;
    SPDLOG_WARN(
        "  write_out: fast stop requested — remaining cells not written; "
        "every file with all its phases has its final name, a per_scene "
        "file cut short keeps its hidden staging name (see the run "
        "manifest's output_partial_files)");
  }
  if (const auto removed = other_layout_leaves_removed() - removed_before;
      removed > 0)
  {
    SPDLOG_INFO(
        "  write_out: removed {} result file(s) of the other "
        "output_partition left in the output directory by an earlier run",
        removed);
  }

  // Hydro generation against its head curve at the final volumes: one
  // line, a warning above `sanity_options.hydro_factor_tolerance`.
  if (const auto& sanity = m_options_.sanity_options();
      sanity.effective_enable())
  {
    const auto report = summarize_hydro_factor_gaps(
        m_simulation_.hydro_factor_gaps(),
        sanity.effective_hydro_factor_tolerance(),
        static_cast<std::size_t>(
            std::max(Int {0}, sanity.effective_max_offenders())));
    if (report.exceeds) {
      SPDLOG_WARN("  {}", report.message);
    } else if (!report.message.empty()) {
      SPDLOG_INFO("  {}", report.message);
    }
  }

  // ── Write consolidated solution.csv ─────────────────────────────────────
  // All parallel write tasks have completed; now collect solution values
  // from every (scene, phase) system and write solution.csv in scene/phase
  // order.  This avoids any concurrent file access and guarantees a
  // deterministic, sorted output regardless of task completion order.

  // SolutionRow + solution_csv_columns()/solution_csv_cells() live in
  // <gtopt/solution_csv.hpp> so the column layout is defined once (header and
  // per-row cells cannot drift) and can be unit-tested without a full
  // PlanningLP — see test/source/test_solution_csv.cpp.  Arrow writes it.
  std::vector<SolutionRow> rows;
  rows.reserve(static_cast<std::size_t>(num_scenes)
               * static_cast<std::size_t>(num_phases));

  const auto& sddp = m_sddp_summary_;
  const auto build = build_info();

  for (const auto& phase_systems : m_systems_) {
    for (const auto& system : phase_systems) {
      const auto& li = system.linear_interface();
      // Normalise status for unsolved cells: report -1 / "unknown"
      // regardless of low_memory_mode.  Otherwise `low_memory=off`
      // would leave a live CPLEX/HiGHS backend that returns status 3
      // ("iteration_limit" / not-yet-solved) while `compress` would
      // report -1 (cached !is_optimal after release_backend).  Both
      // mean the same thing semantically — the cell was never solved
      // — and differing values break solution.csv invariance across
      // the two modes.
      //
      // A MIP stopped at its limit whose incumbent was polished is
      // reported as `limit_polished` (5), not optimal: the fixed LP solved
      // to optimality, but the MIP did not.
      //
      // A non-optimal cell proven primal (dual) infeasible is reported as
      // `infeasible` (`unbounded`), not `unknown` (#1046).  The
      // live backend answers when it is still loaded; a released backend
      // (low_memory) falls back to the solve's own classification in
      // `SolverStats`.  The objective of a non-optimal cell is
      // meaningless, so it is written as NaN.
      const auto& polish = li.last_mip_polish();
      const bool optimal = li.is_optimal();
      const auto& stats = li.solver_stats();
      auto status = optimal ? li.get_status() : -1;
      if (!optimal) {
        if (li.is_prim_infeasible() || stats.primal_infeasible > 0) {
          status = solution_status_infeasible;
        } else if (li.is_dual_infeasible() || stats.dual_infeasible > 0) {
          status = solution_status_unbounded;
        }
      }
      // So is a MIP plan the gas SLP did not confirm within its passes.
      if ((polish.polished && !polish.mip_optimal)
          || (optimal && system.mip_unsettled()))
      {
        status = solution_status_limit_polished;
      }
      // An unpolished incumbent kept after a limit stop (#1131): its primal
      // is written, so the row says so instead of `unknown`.  The objective
      // is the one the polish recorded before its fixed LP failed; without
      // a polish it is not reliably cached in every low_memory mode (NaN).
      const auto sol = li.solution_bound();
      const double obj_value =
          sol.objective.value_or(std::numeric_limits<double>::quiet_NaN());
      if (!optimal && li.has_usable_solution()) {
        status = solution_status_limit_incumbent;
      }
      // The bound of one SDDP cell (subproblem plus cuts) says nothing about
      // the policy; the run's gap is in `gap`.
      const bool with_bound =
          m_options_.method_type_enum() == MethodType::monolithic;
      const auto bound = with_bound ? sol.best_bound : std::nullopt;
      const auto bgap = with_bound ? sol.gap : std::nullopt;
      rows.push_back({
          .scene_uid = system.scene().uid(),
          .phase_uid = system.phase().uid(),
          .status = status,
          .obj_value = obj_value,
          // Backend returns std::nullopt when kappa is unavailable; we
          // store -1 in the CSV to mirror the "unset" convention used
          // elsewhere in the stats pipeline.  Downstream readers treat
          // negative kappa as "unknown" and must not fold it into max.
          .kappa = li.get_kappa().value_or(-1.0),
          .max_kappa = sddp.max_kappa,
          .gap = sddp.gap,
          .gap_change = sddp.gap_change,
          .solve_ticks = li.solver_stats().total_solve_ticks,
          .solve_time_s = li.solver_stats().total_solve_time_s,
          .solve_calls = li.solver_stats().total_solve_calls(),
          .infeasible_count = li.solver_stats().infeasible_count,
          .scale_objective = li.scale_objective(),
          .best_bound =
              bound.transform([](const SolverBound& b) { return b.value; }),
          .bound_gap_abs =
              bgap.transform([](const BoundGap& g) { return g.abs; }),
          .bound_gap = bgap.and_then([](const BoundGap& g) { return g.rel; }),
          .bound_approximate = bound.has_value() && bound->approximate,
          .relaxed_tolerance =
              with_bound ? sol.relaxed_tolerance : std::optional<bool> {},
          .gtopt_version = build.version,
          .gtopt_revision = build.git_revision,
      });
    }
  }

  // Sort rows by (scene_uid, phase_uid) for a deterministic output order.
  std::ranges::sort(rows,
                    [](const SolutionRow& a, const SolutionRow& b)
                    {
                      if (a.scene_uid != b.scene_uid) {
                        return a.scene_uid < b.scene_uid;
                      }
                      return a.phase_uid < b.phase_uid;
                    });

  const auto out_dir = std::filesystem::path(m_options_.output_directory());
  const auto sol_path = out_dir / "solution.csv";

  const bool with_kappa = options().kappa_enabled();
  // Confidential market mode: the objective holds the offer-cost term, so
  // the public solution.csv leaves obj_value empty and the full file goes
  // to the sealed `solution_full.csv.gtseal` (docs/security/
  // encrypted-inputs.md, output audit).
  const bool confidential = confidential_mode_active();
  if (auto written =
          solution_csv_table(rows, with_kappa, /*omit_objective=*/confidential)
              .write(
                  sol_path, /*confidential=*/false, fio::FileClass::critical);
      !written) [[unlikely]]
  {
    // Never left truncated (staged, #876), and counted: a run
    // whose solution.csv is missing exits 7 (it used to exit 0).
    SPDLOG_CRITICAL("Cannot write solution file '{}': {}",
                    sol_path.string(),
                    written.error());
    record_output_write_failure("solution.csv", written.error());
    return;
  }
  if (confidential && ConfidentialMode::instance().audit_sealed()) {
    if (auto full =
            solution_csv_table(rows, with_kappa, /*omit_objective=*/false)
                .to_csv();
        !full)
    {
      SPDLOG_WARN("Cannot format solution_full.csv: {}", full.error());
    } else if (auto w = ConfidentialMode::instance().write_sealed(
                   out_dir / "solution_full.csv", *full);
               !w)
    {
      record_output_write_failure("solution_full.csv", w.error());
    }
  }

  // ── risk_measure.csv: mean-CVaR values (risk_measure = cvar) ──────────
  // One row per (scene, phase, scenario): scenario cost O_s, η, u_s, the
  // dual μ_s and the risk-adjusted probability π_s = (1 − λ) p_s + μ_s.
  // `gtopt_cost_recovery` reweights the scenarios with ζ_s = π_s / p_s.
  {
    CsvTable risk_table {risk_measure_csv_columns()};
    std::vector<const SystemLP*> risk_cells;
    for (const auto& phase_systems : m_systems_) {
      for (const auto& system : phase_systems) {
        if (system.cvar_layout() && system.cvar_solution()) {
          risk_cells.push_back(&system);
        }
      }
    }
    std::ranges::sort(risk_cells,
                      [](const SystemLP* a, const SystemLP* b)
                      {
                        if (a->scene().uid() != b->scene().uid()) {
                          return a->scene().uid() < b->scene().uid();
                        }
                        return a->phase().uid() < b->phase().uid();
                      });
    for (const auto* system : risk_cells) {
      const auto& sol = system->cvar_solution();
      const auto& layout = system->cvar_layout();
      if (!sol || !layout) {
        continue;
      }
      const CvarSolution& solution = *sol;
      const CvarLayout& cvar_layout = *layout;
      for (const auto& r : solution.scenarios) {
        risk_table.add_row(risk_measure_csv_cells(system->scene().uid().value(),
                                                  system->phase().uid().value(),
                                                  solution.eta,
                                                  cvar_layout,
                                                  r));
      }
    }
    if (!risk_cells.empty()) {
      if (auto written = risk_table.write(out_dir / "risk_measure.csv");
          !written) [[unlikely]]
      {
        SPDLOG_ERROR("Cannot write risk measure file: {}", written.error());
      }
    }
  }

  // ── pricing.csv: post-MIP pricing provenance (pricing_mode) ────────────
  // One row per MIP cell whose duals were recovered (or whose mode was not
  // the default), so a study can tell which method produced the published
  // prices and whether a cell fell back to fixed prices.
  struct PricingRow
  {
    Uid scene_uid;
    Uid phase_uid;
    PricingOutcome outcome;
  };
  std::vector<PricingRow> pricing_rows;
  for (const auto& phase_systems : m_systems_) {
    for (const auto& system : phase_systems) {
      const auto& po = system.linear_interface().last_pricing();
      if (pricing_outcome_reportable(po)) {
        pricing_rows.push_back({
            .scene_uid = system.scene().uid().value(),
            .phase_uid = system.phase().uid().value(),
            .outcome = po,
        });
      }
    }
  }
  if (!pricing_rows.empty()) {
    std::ranges::sort(pricing_rows,
                      [](const PricingRow& a, const PricingRow& b)
                      {
                        if (a.scene_uid != b.scene_uid) {
                          return a.scene_uid < b.scene_uid;
                        }
                        return a.phase_uid < b.phase_uid;
                      });
    CsvTable pricing_table {pricing_csv_columns()};
    for (const auto& r : pricing_rows) {
      pricing_table.add_row(pricing_csv_cells(
          r.scene_uid, r.phase_uid, r.outcome, confidential_mode_active()));
    }
    if (auto written = pricing_table.write(out_dir / "pricing.csv"); !written)
        [[unlikely]]
    {
      SPDLOG_ERROR("Cannot write pricing file: {}", written.error());
    }
  }
}

std::expected<void, Error> PlanningLP::resolve_scene_phases(
    SceneIndex scene_index,
    phase_systems_t& phase_systems,
    const SolverOptions& lp_opts)
{
  [[maybe_unused]] const auto num_phases = std::ssize(phase_systems);
  SPDLOG_DEBUG("  Solving scene {} ({} phase(s))", scene_index, num_phases);

  // Configure per-scene/phase solver log files when detailed mode is active
  const auto log_mode = lp_opts.log_mode.value_or(
      DefaultRef<SolverLogMode> {"solver", "log-mode"});
  const auto log_dir = m_options_.log_directory();

  // First cell of this scene that stopped at a limit (time / node /
  // solution) holding a feasible MIP incumbent (#1131).  Such a cell is
  // not a failure: its incumbent is kept, the output checks run on it and
  // its primal is written; the scene reports the stop at the end, so the
  // run is classified Partial ("feasible, not proven optimal").
  std::optional<Error> incumbent_stop;

  for (auto&& [phase_index, system_sp] : enumerate<PhaseIndex>(phase_systems)) {
    SPDLOG_TRACE("    Solving scene {} phase {} ({} cols, {} rows)",
                 scene_index,
                 phase_index,
                 system_sp.linear_interface().get_numcols(),
                 system_sp.linear_interface().get_numrows());

    if (log_mode == SolverLogMode::detailed && !log_dir.empty()) {
      std::error_code dir_ec;  // a solver log is best effort
      sandbox_create_directories(log_dir, dir_ec);
      auto& li = system_sp.linear_interface();
      li.set_log_file(
          (std::filesystem::path(log_dir)
           / std::format(
               "{}_sc{}_ph{}", li.solver_name(), scene_index, phase_index))
              .string());
    }

    // Tag the LP with the Monolithic context so fallback warnings carry
    // the same (scene, phase) key as the surrounding info logs.
    system_sp.linear_interface().set_log_tag(
        std::format("Monolithic [s{} p{}]", scene_index, phase_index));

    auto result = system_sp.resolve(lp_opts);
    // A non-optimal stop that still holds a usable solution (a MIP
    // incumbent, polished or not): keep going with it (#1131).  Any other
    // error, and every hard failure, ends the scene as before.
    bool kept_incumbent = !result
        && result.error().code == ErrorCode::SolverError
        && system_sp.linear_interface().has_usable_solution();
    // This cell set `incumbent_stop` (a later optimal re-solve clears it).
    const bool first_stop_here = kept_incumbent && !incumbent_stop.has_value();
    if (kept_incumbent) {
      auto& li = system_sp.linear_interface();
      // Unpolished incumbent (`mip_polish = false`, or the fixed LP
      // failed): a MIP has no LP duals, so the dual / reduced-cost getters
      // must not serve the backend's MIP scratch.
      if (!li.is_optimal()) {
        li.mark_duals_unavailable();
      }
      SPDLOG_WARN(
          "  Scene {} phase {}: {} — keeping the feasible incumbent (not "
          "proven optimal{}): its primal is written and the output checks "
          "run on it; gas SLP, reserve-market settlement and the "
          "re-solving AC refinements (ldf_ac_check = slp, ac_check = "
          "derate) are skipped",
          scene_index,
          phase_index,
          result.error().message,
          li.duals_unavailable() ? ", duals unavailable" : "");
      if (!incumbent_stop.has_value()) {
        auto error = std::move(result.error());
        error.message += std::format(
            ", stopped at scene {} phase {} with a feasible incumbent",
            scene_index,
            phase_index);
        incumbent_stop = std::move(error);
      }
    } else if (!result) {
      // Log the solver error with scene/phase context before writing the LP
      SPDLOG_WARN("  Scene {} phase {}: {}",
                  scene_index,
                  phase_index,
                  result.error().message);

      // Write the problematic model to the log directory for debugging ONLY
      // when lp_error or lp_debug is set (both default OFF).  Otherwise an
      // infeasible cell on a large monolithic case would dump a multi-GB
      // error*.lp every time.  lp_debug implies lp_error (auto-enable);
      // lp_error turns it on by itself.  Mirrors the SDDP forward-pass gate.
      if (m_options_.lp_error() || m_options_.lp_debug()) {
        const auto log_dir = m_options_.log_directory();
        std::error_code dir_ec;  // failure → write_lp warning below
        sandbox_create_directories(log_dir, dir_ec);
        const auto filename = (std::filesystem::path(log_dir)
                               / as_label("error", scene_index, phase_index))
                                  .string();
        if (auto lp_result = system_sp.write_lp(filename)) {
          SPDLOG_ERROR("  Infeasible LP written to: {}", *lp_result);
        } else {
          SPDLOG_WARN("{}", lp_result.error().message);
        }
      }

      // LP diagnostic analysis is performed by run_gtopt after the solver
      // exits.  It scans the log directory for error*.lp files and runs
      // gtopt_check_lp on them with richer output (AI, IIS, parallel).

      auto error = std::move(result.error());
      error.message += std::format(
          ", failed at scene {} phase {}", scene_index, phase_index);

      return std::unexpected(std::move(error));
    }

    SPDLOG_DEBUG("    Scene {} phase {} solved {}",
                 scene_index,
                 phase_index,
                 kept_incumbent ? "to a feasible incumbent" : "ok");

    // Gas SLP: re-linearise `weymouth_mode: linearized` pipes at the
    // solution through the standard `update_lp` dispatch and re-solve
    // (no-op unless `gas_options.slp_iterations` > 0).  Not on a kept
    // incumbent: its re-solve would run the stopped MIP again.
    auto slp = kept_incumbent ? std::expected<GasSlpStats, Error> {}
                              : gas_slp_refine(system_sp, lp_opts);
    if (!slp) {
      auto error = std::move(slp.error());
      error.message += std::format(
          ", gas SLP at scene {} phase {}", scene_index, phase_index);
      return std::unexpected(std::move(error));
    }
    if (!slp->incumbent_stop.empty()) {
      kept_incumbent = true;
      // Not `first_stop_here`: an optimal N-1 re-solve settles no gas flow.
      if (!incumbent_stop.has_value()) {
        incumbent_stop = Error {
            .code = ErrorCode::SolverError,
            .message = std::format(
                "{}, stopped at scene {} phase {} with a feasible dispatch",
                slp->incumbent_stop,
                scene_index,
                phase_index),
        };
      }
    }

    // Reserve market stage-2 pay-as-bid settlement on a clone of the
    // solved LP (default on; `reserve_market_options.settlement = false`
    // turns it off).  Not on a kept incumbent: the settlement prices with
    // the stage-1 duals, which a stopped MIP does not have.
    if (auto rm = kept_incumbent ? std::expected<void, Error> {}
                                 : reserve_market_settle(system_sp, lp_opts);
        !rm)
    {
      auto error = std::move(rm.error());
      error.message +=
          std::format(", reserve market settlement at scene {} phase {}",
                      scene_index,
                      phase_index);
      return std::unexpected(std::move(error));
    }

    // A kept incumbent (#1131, #1214): the AC refinements that
    // RE-SOLVE the cell — the LinDistFlow SLP (`ldf_ac_check = slp`) and
    // the AC derate loop (`ac_check = derate`) — would run the stopped
    // MIP again (another limit stop, now a hard error, or a different
    // incumbent than the one reported).  They are skipped; the report
    // modes (and the AC-OPF post-check, which reads the primal only) run
    // on the incumbent like the other output checks.
    const auto resolving_hook = [&](auto config_of, auto is_resolving)
    {
      if (!kept_incumbent) {
        return false;
      }
      try {
        return is_resolving(config_of(system_sp.options().model_options()));
      } catch (const std::invalid_argument&) {
        return false;  // the hook itself reports the bad option
      }
    };
    const bool skip_ldf_slp = system_sp.options().use_lindistflow()
        && resolving_hook([](const auto& mo) { return LdfAcConfig::from(mo); },
                          [](const LdfAcConfig& c)
                          { return c.mode == LdfAcMode::slp; });
    const auto warn_skipped = [&](std::string_view hook)
    {
      SPDLOG_WARN(
          "  Scene {} phase {}: {} re-solves the cell; skipped on the kept "
          "incumbent (not proven optimal)",
          scene_index,
          phase_index,
          hook);
    };
    if (skip_ldf_slp) {
      warn_skipped("ldf_ac_check = slp");
    }

    // LinDistFlow AC check / SLP (`model_options.ldf_ac_check`; no-op
    // when off or when the network model is not lindistflow).
    if (auto ac = skip_ldf_slp ? std::expected<LdfAcStats, Error> {}
                               : ldf_ac_refine(system_sp, lp_opts);
        !ac)
    {
      auto error = std::move(ac.error());
      error.message +=
          std::format(", LinDistFlow AC check at scene {} phase {}",
                      scene_index,
                      phase_index);
      return std::unexpected(std::move(error));
    }

    // Preventive N-1 / N-k screening (`model_options.contingency_mode`;
    // no-op when off).  Before the AC check, so it sees the secure
    // dispatch.
    auto ctg = contingency_refine(system_sp, lp_opts);
    if (!ctg) {
      auto error = std::move(ctg.error());
      error.message += std::format(
          ", contingency check at scene {} phase {}", scene_index, phase_index);
      return std::unexpected(std::move(error));
    }
    // `preventive` re-solved the MIP: the status of the cell is the one of
    // its last MIP solve, not of the unsecured one.
    if (ctg->mip_resolves > 0) {
      kept_incumbent = !ctg->incumbent_stop.empty();
      if (kept_incumbent && !incumbent_stop.has_value()) {
        incumbent_stop = Error {
            .code = ErrorCode::SolverError,
            .message = std::format(
                "{}, N-1 MIP re-solve stopped at scene {} phase {} with a "
                "feasible incumbent",
                ctg->incumbent_stop,
                scene_index,
                phase_index),
        };
      } else if (!kept_incumbent && first_stop_here) {
        incumbent_stop.reset();
      }
    }
    const bool skip_ac_derate = !system_sp.options().use_lindistflow()
        && resolving_hook([](const auto& mo)
                          { return AcCheckConfig::from(mo); },
                          [](const AcCheckConfig& c)
                          { return c.mode == AcCheckMode::derate; });
    if (skip_ac_derate) {
      warn_skipped("ac_check = derate");
    }

    // Transmission AC check (`model_options.ac_check`; no-op when off).
    if (auto ac = skip_ac_derate ? std::expected<AcCheckStats, Error> {}
                                 : ac_check_refine(system_sp, lp_opts);
        !ac)
    {
      auto error = std::move(ac.error());
      error.message += std::format(
          ", AC check at scene {} phase {}", scene_index, phase_index);
      return std::unexpected(std::move(error));
    }

    // AC optimal power flow (`model_options.ac_opf_mode`; no-op when off).
    if (auto opf = ac_opf_refine(system_sp, lp_opts); !opf) {
      auto error = std::move(opf.error());
      error.message += std::format(
          ", AC-OPF at scene {} phase {}", scene_index, phase_index);
      return std::unexpected(std::move(error));
    }

    // Update state-variable dependents with the last solution.  Read
    // in physical space (`get_col_sol`) so `LinearInterface`'s optimal-
    // only bound-clamp scrubs solver-tolerance noise before the pin —
    // otherwise a `col_sol = uppb + eps` would propagate into a
    // target column's equality pin and make the dependent LP trivially
    // infeasible.  The physical value is descaled once inside each
    // target `set_col` call (target's col_scale), so no extra raw-
    // space arithmetic re-introduces noise.
    //
    // That clamp is optimal-only: a kept incumbent (#1131) is served
    // unclamped, so its state values are clamped here to the source
    // column's own bounds (#1214) — an `efin` a MIP tolerance
    // above `emax` would pin the next phase's `sini` outside
    // [emin, emax].
    const auto& src_li = system_sp.linear_interface();
    const auto solution_vector = src_li.get_col_sol();
    const auto col_low = src_li.get_col_low();
    const auto col_upp = src_li.get_col_upp();

    for (auto&& state_var :
         simulation().state_variables(scene_index, phase_index)
             | std::views::values)
    {
      double solution_value_phys = solution_vector[state_var.col()];
      if (kept_incumbent) {
        const double lo = col_low[state_var.col()];
        const double hi = col_upp[state_var.col()];
        if (lo <= hi) {
          solution_value_phys = std::clamp(solution_value_phys, lo, hi);
        }
      }

      for (auto&& dep_var : state_var.dependent_variables()) {
        auto& target_system =
            system(dep_var.scene_index(), dep_var.phase_index());
        target_system.linear_interface().set_col(dep_var.col(),
                                                 solution_value_phys);
      }
    }
  }

  if (incumbent_stop.has_value()) {
    return std::unexpected(std::move(*incumbent_stop));
  }
  return {};
}

auto PlanningLP::resolve(const SolverOptions& lp_opts)
    -> std::expected<int, Error>
{
  // A run starts with empty AC-OPF warm-start caches: the process-wide
  // cache is keyed by uids only, so an earlier run in this process (another
  // case, another test) must not seed this one.
  AcOpfWarmCache::clear_all();
  const auto num_phases = simulation().phases().size();
  // A `DeferCells` shell has no cells: only a cascade that really runs
  // as a cascade builds every level's LP itself.  Any other method (a
  // one-phase cascade runs monolithic) would solve zero cells, or
  // dereference the empty `systems()`: refuse instead.
  if (m_cells_deferred_ && systems().empty()
      && (m_options_.method_type_enum() != MethodType::cascade
          || multi_phase_method_runs_monolithic(num_phases)))
  {
    return std::unexpected(Error {
        .code = ErrorCode::InternalError,
        .message = std::format(
            "PlanningLP::resolve: the cells were deferred (DeferCells) but "
            "method '{}' with {} phase(s) does not build its own; only a "
            "cascade with at least 2 phases may run on a cell-less shell",
            enum_name(m_options_.method_type_enum()),
            num_phases),
    });
  }
  auto solver = make_planning_method(m_options_, num_phases);
  return solver->solve(*this, lp_opts);
}

}  // namespace gtopt
