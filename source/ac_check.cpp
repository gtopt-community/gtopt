/**
 * @file      ac_check.cpp
 * @brief     AC validation of the DC (Kirchhoff) dispatch on every block
 *            (see ac_check.hpp)
 * @date      2026-11-28
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numbers>
#include <numeric>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#endif
#include <gtopt/ac_check.hpp>
#include <gtopt/ac_network.hpp>
#include <gtopt/ac_opf_system.hpp>
#include <gtopt/ac_power_flow.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/capacitor_lp.hpp>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/generator_profile_lp.hpp>
#include <gtopt/lindistflow.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/output_write_status.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/reserve_zone_lp.hpp>
#include <gtopt/saturating.hpp>
#include <gtopt/solver_monitor.hpp>
#include <gtopt/sparse_lu_dump.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/work_pool.hpp>

namespace gtopt
{

namespace
{

/// The comma / blank separated items of a list option.
[[nodiscard]] std::string lower(std::string_view text)
{
  std::string out(text);
  std::ranges::transform(out,
                         out.begin(),
                         [](unsigned char ch)
                         { return static_cast<char>(std::tolower(ch)); });
  return out;
}

[[nodiscard]] std::vector<std::string> split_list(std::string_view text)
{
  std::vector<std::string> out;
  std::string cur;
  const auto flush = [&]
  {
    if (!cur.empty()) {
      out.push_back(std::move(cur));
      cur.clear();
    }
  };
  for (const char ch : text) {
    if (ch == ',' || ch == ' ' || ch == '\t' || ch == ';') {
      flush();
    } else {
      cur += ch;
    }
  }
  flush();
  return out;
}

[[nodiscard]] std::vector<int> parse_ints(std::string_view text,
                                          std::string_view what)
{
  std::vector<int> out;
  for (const auto& item : split_list(text)) {
    int v = 0;
    const auto* const end = item.data() + item.size();
    const auto [ptr, ec] = std::from_chars(item.data(), end, v);
    if (ec != std::errc {} || ptr != end) {
      throw std::invalid_argument(
          std::format("{}: '{}' is not an integer", what, item));
    }
    out.push_back(v);
  }
  return out;
}

[[nodiscard]] std::optional<AcBlockSelector> parse_selector(
    std::string_view name) noexcept
{
  using enum AcBlockSelector;
  if (name == "peak_demand") {
    return peak_demand;
  }
  if (name == "peak_net_demand") {
    return peak_net_demand;
  }
  if (name == "solar_peak") {
    return solar_peak;
  }
  if (name == "min_demand") {
    return min_demand;
  }
  if (name == "min_net_demand" || name == "night") {
    return min_net_demand;
  }
  if (name == "max_flow") {
    return max_flow;
  }
  if (name == "hours") {
    return hours;
  }
  if (name == "uids") {
    return uids;
  }
  return std::nullopt;
}

}  // namespace

AcCheckConfig AcCheckConfig::from(const ModelOptions& mo)
{
  AcCheckConfig c;
  const auto mode =
      mo.ac_check.value_or(DefaultRef<std::string> {"model", "ac-check"});
  if (mode == "off") {
    c.mode = AcCheckMode::off;
  } else if (mode == "report") {
    c.mode = AcCheckMode::report;
  } else if (mode == "derate") {
    c.mode = AcCheckMode::derate;
  } else {
    throw std::invalid_argument(
        std::format("ac_check must be off, report or derate (got '{}')", mode));
  }
  const auto strategy = mo.ac_check_derate_strategy.value_or(
      DefaultRef<std::string> {"model", "ac-check-derate-strategy"});
  if (strategy == "free") {
    c.strategy = AcDerateStrategy::free;
  } else if (strategy == "freeze") {
    c.strategy = AcDerateStrategy::freeze;
  } else if (strategy == "monotone") {
    c.strategy = AcDerateStrategy::monotone;
  } else if (strategy == "capacity_cuts") {
    c.strategy = AcDerateStrategy::capacity_cuts;
  } else {
    throw std::invalid_argument(std::format(
        "ac_check_derate_strategy must be free, freeze, monotone or "
        "capacity_cuts (got '{}')",
        strategy));
  }
  c.freeze_after = mo.ac_check_derate_freeze_after.value_or(
      DefaultRef<int> {"model", "ac-check-derate-freeze-after"});
  if (c.freeze_after < 0) {
    throw std::invalid_argument("ac_check_derate_freeze_after must be >= 0");
  }
  const auto lu = mo.ac_check_loss_update.value_or(
      DefaultRef<std::string> {"model", "ac-check-loss-update"});
  if (lu == "constant") {
    c.loss_update = AcLossUpdate::constant;
  } else if (lu == "tangent") {
    c.loss_update = AcLossUpdate::tangent;
  } else if (lu == "loss_factors") {
    c.loss_update = AcLossUpdate::loss_factors;
  } else {
    throw std::invalid_argument(std::format(
        "ac_check_loss_update must be constant, tangent or loss_factors "
        "(got '{}')",
        lu));
  }
  if (const auto mu = mo.ac_check_mva_update.value_or(
          DefaultRef<std::string> {"model", "ac-check-mva-update"});
      mu == "constant")
  {
    c.mva_update = AcMvaUpdate::constant;
  } else if (mu == "tangent") {
    c.mva_update = AcMvaUpdate::tangent;
  } else {
    throw std::invalid_argument(std::format(
        "ac_check_mva_update must be constant or tangent (got '{}')", mu));
  }
  c.voltage_rows = mo.ac_check_voltage_rows.value_or(
      DefaultRef<bool> {"model", "ac-check-voltage-rows"});
  c.voltage_row_cost = mo.ac_check_voltage_row_cost.value_or(
      DefaultRef<double> {"model", "ac-check-voltage-row-cost"});
  if (!(c.voltage_row_cost >= 0.0) || !std::isfinite(c.voltage_row_cost)) {
    throw std::invalid_argument(
        "ac_check_voltage_row_cost must be finite and >= 0");
  }
  c.voltage_trust_region = mo.ac_check_voltage_trust_region.value_or(
      DefaultRef<double> {"model", "ac-check-voltage-trust-region"});
  if (!(c.voltage_trust_region >= 0.0)
      || !std::isfinite(c.voltage_trust_region))
  {
    throw std::invalid_argument(
        "ac_check_voltage_trust_region must be finite and >= 0");
  }
  c.reoptimize_investment = mo.ac_check_reoptimize_investment.value_or(
      DefaultRef<bool> {"model", "ac-check-reoptimize-investment"});
  c.reactive_invest =
      mo.ac_check_reactive_invest.value_or(c.reoptimize_investment);
  c.max_mip_resolves = mo.ac_check_max_mip_resolves.value_or(
      DefaultRef<int> {"model", "ac-check-max-mip-resolves"});
  if (c.max_mip_resolves < 0) {
    throw std::invalid_argument("ac_check_max_mip_resolves must be >= 0");
  }
  c.reactive_candidates = mo.ac_check_reactive_candidates.value_or(
      DefaultRef<bool> {"model", "ac-check-reactive-candidates"});
  c.reactive_step = mo.ac_check_reactive_step.value_or(
      DefaultRef<double> {"model", "ac-check-reactive-step"});
  if (c.reactive_step <= 0.0 || std::isnan(c.reactive_step)) {
    throw std::invalid_argument("ac_check_reactive_step must be > 0");
  }
  if (const auto m = lower(mo.ac_check_reactive_candidate_model.value_or(
          DefaultRef<std::string> {"model",
                                   "ac-check-reactive-candidate-model"}));
      m == "switched")
  {
    c.candidate_model = AcCandidateModel::switched;
  } else if (m == "stepped") {
    c.candidate_model = AcCandidateModel::stepped;
  } else if (m == "fixed") {
    c.candidate_model = AcCandidateModel::fixed;
  } else {
    throw std::invalid_argument(std::format(
        "ac_check_reactive_candidate_model must be switched, stepped or fixed "
        "(got '{}')",
        m));
  }
  c.candidates_pv = mo.ac_check_reactive_candidates_pv.value_or(
      DefaultRef<bool> {"model", "ac-check-reactive-candidates-pv"});
  c.candidate_cost = mo.ac_check_reactive_candidate_cost.value_or(
      DefaultRef<double> {"model", "ac-check-reactive-candidate-cost"});
  if (!(c.candidate_cost >= 0.0) || !std::isfinite(c.candidate_cost)) {
    throw std::invalid_argument(
        "ac_check_reactive_candidate_cost must be finite and >= 0");
  }
  const auto cal = lower(mo.ac_check_calibrate.value_or(
      DefaultRef<std::string> {"model", "ac-check-calibrate"}));
  if (cal != "off" && cal != "voltage" && cal != "strength" && cal != "both") {
    throw std::invalid_argument(std::format(
        "ac_check_calibrate must be off, voltage, strength or both (got "
        "'{}')",
        cal));
  }
  c.calibrate_voltage = cal == "voltage" || cal == "both";
  c.calibrate_strength = cal == "strength" || cal == "both";
  const auto czones = lower(mo.ac_check_calibrate_zones.value_or(
      DefaultRef<std::string> {"model", "ac-check-calibrate-zones"}));
  if (czones != "reserve" && czones != "system" && czones != "explicit") {
    throw std::invalid_argument(std::format(
        "ac_check_calibrate_zones must be reserve, system or explicit (got "
        "'{}')",
        czones));
  }
  c.calibrate_margin = mo.ac_check_calibrate_margin.value_or(
      DefaultRef<double> {"model", "ac-check-calibrate-margin"});
  c.calibrate_slack_q = mo.ac_check_calibrate_slack_q.value_or(
      DefaultRef<bool> {"model", "ac-check-calibrate-slack-q"});
  if (!(c.calibrate_margin >= 0.0)) {
    throw std::invalid_argument("ac_check_calibrate_margin must be >= 0");
  }
  const auto slack = mo.ac_check_slack.value_or(
      DefaultRef<std::string> {"model", "ac-check-slack"});
  if (slack == "single") {
    c.slack = AcCheckSlack::single;
  } else if (slack == "headroom") {
    c.slack = AcCheckSlack::headroom;
  } else if (slack == "pmax") {
    c.slack = AcCheckSlack::pmax;
  } else {
    throw std::invalid_argument(std::format(
        "ac_check_slack must be single, headroom or pmax (got '{}')", slack));
  }
  c.q_limits = mo.ac_check_q_limits.value_or(
      DefaultRef<bool> {"model", "ac-check-q-limits"});
  c.emit_operating_points = mo.ac_check_emit_operating_points.value_or(
      DefaultRef<Bool> {"model", "ac-check-emit-operating-points"});
  c.shunt_control = mo.ac_check_shunt_control.value_or(
      DefaultRef<bool> {"model", "ac-check-shunt-control"});
  if (const auto d = lower(mo.ac_check_shunt_dispatch.value_or(
          DefaultRef<std::string> {"model", "ac-check-shunt-dispatch"}));
      d == "auto")
  {
    c.shunt_dispatch = AcShuntDispatch::automatic;
  } else if (d == "steps") {
    c.shunt_dispatch = AcShuntDispatch::steps;
  } else {
    throw std::invalid_argument(std::format(
        "ac_check_shunt_dispatch must be auto or steps (got '{}')", d));
  }
  c.tolerance = mo.ac_check_tolerance.value_or(
      DefaultRef<double> {"model", "ac-check-tolerance"});
  c.threads = mo.ac_check_threads.value_or(
      DefaultRef<int> {"model", "ac-check-threads"});
  const auto chunk = mo.ac_check_chunk_mode.value_or(
      DefaultRef<std::string> {"model", "ac-check-chunk-mode"});
  if (chunk == "per_scene") {
    c.chunk_mode = AcChunkMode::per_scene;
  } else if (chunk == "per_block") {
    c.chunk_mode = AcChunkMode::per_block;
  } else if (chunk == "chunked") {
    c.chunk_mode = AcChunkMode::chunked;
  } else {
    throw std::invalid_argument(std::format(
        "ac_check_chunk_mode must be per_scene, per_block or chunked (got "
        "'{}')",
        chunk));
  }
  c.chunk_size = mo.ac_check_chunk_size.value_or(
      DefaultRef<int> {"model", "ac-check-chunk-size"});
  if (c.chunk_size < 0) {
    throw std::invalid_argument("ac_check_chunk_size must be >= 0");
  }
  const auto warm = mo.ac_check_warm_start.value_or(
      DefaultRef<std::string> {"model", "ac-check-warm-start"});
  if (warm == "none") {
    c.warm_start = AcWarmStart::none;
  } else if (warm == "previous_iteration") {
    c.warm_start = AcWarmStart::previous_iteration;
  } else if (warm == "scenario") {
    c.warm_start = AcWarmStart::scenario;
  } else if (warm == "neighbor_block") {
    c.warm_start = AcWarmStart::neighbor_block;
  } else if (warm == "auto") {
    c.warm_start = AcWarmStart::automatic;
  } else {
    throw std::invalid_argument(std::format(
        "ac_check_warm_start must be none, previous_iteration, scenario, "
        "neighbor_block or auto (got '{}')",
        warm));
  }
  c.warm_max_iterations = mo.ac_check_warm_max_iterations.value_or(
      DefaultRef<int> {"model", "ac-check-warm-max-iterations"});
  if (c.warm_max_iterations < 1) {
    throw std::invalid_argument("ac_check_warm_max_iterations must be >= 1");
  }
  c.vmin_floor = mo.ac_check_vmin_floor.value_or(
      DefaultRef<double> {"model", "ac-check-vmin-floor"});
  if (c.vmin_floor < 0.0 || !(c.vmin_floor < 1.0)) {
    throw std::invalid_argument(std::format(
        "ac_check_vmin_floor must be in [0, 1) (got {})", c.vmin_floor));
  }
  if (const auto lm = lower(mo.ac_check_lindistflow.value_or(
          DefaultRef<std::string> {"model", "ac-check-lindistflow"}));
      lm == "skip")
  {
    c.lindistflow = AcCheckLindistflow::skip;
  } else if (lm == "system") {
    c.lindistflow = AcCheckLindistflow::system;
  } else {
    throw std::invalid_argument(std::format(
        "ac_check_lindistflow must be skip or system (got '{}')", lm));
  }
  // the LinDistFlow start is the default of the whole-system check only
  // (it needs the LP's w columns); the DC model keeps `dc`
  const auto* const cs_default =
      c.lindistflow == AcCheckLindistflow::system ? "ldf" : "dc";
  if (const auto cs = lower(mo.ac_check_cold_start.value_or(cs_default));
      cs == "dc")
  {
    c.cold_start = AcColdStart::dc;
  } else if (cs == "flat") {
    c.cold_start = AcColdStart::flat;
  } else if (cs == "ldf") {
    c.cold_start = AcColdStart::ldf;
  } else {
    throw std::invalid_argument(std::format(
        "ac_check_cold_start must be dc, flat or ldf (got '{}')", cs));
  }
  if (mo.ac_check_slack_buses) {
    c.slack_buses = split_list(*mo.ac_check_slack_buses);
  }
  c.voltage_control = mo.ac_check_voltage_control.value_or(
      DefaultRef<bool> {"model", "ac-check-voltage-control"});
  c.pv_dispatched = mo.ac_check_pv_dispatched.value_or(
      DefaultRef<bool> {"model", "ac-check-pv-dispatched"});
  c.q_limits_retry = mo.ac_check_q_limits_retry.value_or(
      c.lindistflow == AcCheckLindistflow::system);
  if (const auto va = lower(mo.ac_check_validator.value_or(
          DefaultRef<std::string> {"model", "ac-check-validator"}));
      va == "power_flow")
  {
    c.validator = AcValidator::power_flow;
  } else if (va == "opf") {
    c.validator = AcValidator::opf;
    // the AC-OPF solver settings; ac_opf_mode itself is independent
    const auto oc = AcOpfConfig::from(mo);
    c.opf.method = oc.method;
    c.opf.nlp_linear_solver = oc.nlp_linear_solver;
    c.opf.tolerance = oc.tolerance;
    c.opf.max_iterations = oc.max_iterations;
    c.opf.nlp_max_iterations = oc.nlp_max_iterations;
    c.opf.vmin = oc.vmin;
    c.opf.vmax = oc.vmax;
  } else {
    throw std::invalid_argument(std::format(
        "ac_check_validator must be power_flow or opf (got '{}')", va));
  }
  const auto lin = lower(mo.ac_check_linear_solver.value_or(
      DefaultRef<std::string> {"model", "ac-check-linear-solver"}));
  c.linear_auto = lin == "auto";
  if (!c.linear_auto) {
    const auto parsed = sparse_lu::parse_backend(lin);
    if (!parsed) {
      throw std::invalid_argument(std::format(
          "ac_check_linear_solver must be auto, builtin, klu, eigen or "
          "superlu (got '{}')",
          lin));
    }
    c.linear_solver = *parsed;
    if (!sparse_lu::is_available(c.linear_solver)) {
      const auto& info = sparse_lu::backend_info(c.linear_solver);
      throw std::invalid_argument(std::format(
          "ac_check_linear_solver = {}: not available ({})", lin, info.note));
    }
  }
  const auto pm = mo.ac_check_lu_pivot_mode.value_or(
      DefaultRef<std::string> {"model", "ac-check-lu-pivot-mode"});
  if (const auto mode = sparse_lu::parse_pivot_mode(pm)) {
    c.lu_pivot_mode = *mode;
  } else {
    throw std::invalid_argument(std::format(
        "ac_check_lu_pivot_mode must be relative or absolute (got '{}')", pm));
  }
  const auto tm = mo.ac_check_tie_mode.value_or(
      DefaultRef<std::string> {"model", "ac-check-tie-mode"});
  if (const auto mode = acpf::parse_zero_impedance_mode(tm);
      mode && *mode != acpf::ZeroImpedanceMode::open)
  {
    c.tie_mode = *mode;
  } else {
    throw std::invalid_argument(
        std::format("ac_check_tie_mode must be merge or floor (got '{}')", tm));
  }
  c.lu_growth_limit = mo.ac_check_lu_growth_limit.value_or(
      DefaultRef<double> {"model", "ac-check-lu-growth-limit"});
  c.lu_threshold_fallback = mo.ac_check_lu_threshold_fallback.value_or(
      DefaultRef<bool> {"model", "ac-check-lu-threshold-fallback"});
  if (!std::isfinite(c.lu_growth_limit)
      || (c.lu_growth_limit != 0.0 && c.lu_growth_limit < 1.0))
  {
    throw std::invalid_argument(
        std::format("ac_check_lu_growth_limit must be 0 (off) or a finite "
                    "value >= 1 (got {})",
                    c.lu_growth_limit));
  }
  const auto blocks = mo.ac_check_blocks.value_or(
      DefaultRef<std::string> {"model", "ac-check-blocks"});
  if (blocks == "all") {
    c.blocks = AcCheckBlocks::all;
  } else if (blocks == "selected") {
    c.blocks = AcCheckBlocks::selected;
  } else {
    throw std::invalid_argument(std::format(
        "ac_check_blocks must be all or selected (got '{}')", blocks));
  }
  {
    const std::string names = mo.ac_check_block_selectors.value_or(
        DefaultRef<std::string> {"model", "ac-check-block-selectors"});
    for (const auto& name : split_list(names)) {
      const auto sel = parse_selector(name);
      if (!sel) {
        throw std::invalid_argument(std::format(
            "ac_check_block_selectors: unknown selector '{}' (peak_demand, "
            "peak_net_demand, solar_peak, night, min_demand, "
            "min_net_demand, max_flow, hours, uids)",
            name));
      }
      if (std::ranges::find(c.selector_names, name) == c.selector_names.end()) {
        c.selectors.push_back(*sel);
        c.selector_names.push_back(name);
      }
    }
    if (c.selectors.empty()) {
      throw std::invalid_argument("ac_check_block_selectors is empty");
    }
  }
  c.blocks_per_selector = mo.ac_check_blocks_per_selector.value_or(
      DefaultRef<int> {"model", "ac-check-blocks-per-selector"});
  if (c.blocks_per_selector < 1) {
    throw std::invalid_argument("ac_check_blocks_per_selector must be >= 1");
  }
  const auto scope = mo.ac_check_selection_scope.value_or(
      DefaultRef<std::string> {"model", "ac-check-selection-scope"});
  if (scope == "stage") {
    c.scope = AcSelectionScope::stage;
  } else if (scope == "global") {
    c.scope = AcSelectionScope::global;
  } else {
    throw std::invalid_argument(std::format(
        "ac_check_selection_scope must be stage or global (got '{}')", scope));
  }
  const auto apply = mo.ac_check_subset_apply.value_or(
      DefaultRef<std::string> {"model", "ac-check-subset-apply"});
  if (apply == "checked") {
    c.subset_apply = AcSubsetApply::checked;
  } else if (apply == "stage") {
    c.subset_apply = AcSubsetApply::stage;
  } else if (apply == "all") {
    c.subset_apply = AcSubsetApply::all;
  } else {
    throw std::invalid_argument(std::format(
        "ac_check_subset_apply must be checked, stage or all (got '{}')",
        apply));
  }
  c.block_hours =
      parse_ints(mo.ac_check_block_hours.value_or(""), "ac_check_block_hours");
  for (const int h : c.block_hours) {
    if (h < 0 || h > 23) {
      throw std::invalid_argument("ac_check_block_hours must be in 0..23");
    }
  }
  c.block_uids =
      parse_ints(mo.ac_check_block_uids.value_or(""), "ac_check_block_uids");
  const auto uses = [&](AcBlockSelector s)
  { return std::ranges::find(c.selectors, s) != c.selectors.end(); };
  if (c.blocks == AcCheckBlocks::selected && uses(AcBlockSelector::hours)
      && c.block_hours.empty())
  {
    throw std::invalid_argument(
        "ac_check_block_selectors 'hours' needs ac_check_block_hours");
  }
  if (c.blocks == AcCheckBlocks::selected && uses(AcBlockSelector::uids)
      && c.block_uids.empty())
  {
    throw std::invalid_argument(
        "ac_check_block_selectors 'uids' needs ac_check_block_uids");
  }
  c.base_mva = mo.ac_check_base_mva.value_or(
      DefaultRef<double> {"model", "ac-check-base-mva"});
  c.f_base = mo.f_base.value_or(c.f_base);
  if (c.f_base < 0.0) {
    throw std::invalid_argument("f_base must be >= 0 (0 = not fixed)");
  }
  c.iterations = mo.ac_check_iterations.value_or(
      DefaultRef<int> {"model", "ac-check-iterations"});
  c.derate_tolerance = mo.ac_check_derate_tolerance.value_or(
      DefaultRef<double> {"model", "ac-check-derate-tolerance"});
  c.derate_damping = mo.ac_check_derate_damping.value_or(
      DefaultRef<double> {"model", "ac-check-derate-damping"});
  if (!(c.tolerance > 0.0) || !(c.base_mva > 0.0) || c.threads < 0
      || c.iterations < 0 || !(c.derate_tolerance >= 0.0)
      || c.derate_damping <= 0.0 || c.derate_damping > 1.0
      || std::isnan(c.derate_damping))
  {
    throw std::invalid_argument(
        "ac_check_tolerance and ac_check_base_mva must be > 0; "
        "ac_check_threads, ac_check_iterations and "
        "ac_check_derate_tolerance >= 0; ac_check_derate_damping in (0, 1]");
  }
  return c;
}

namespace
{

constexpr double nan_v = std::numeric_limits<double>::quiet_NaN();

/// A unit's operating-point value: the solved one, else the scheduled
/// one when committed, else `off`.
[[nodiscard]] constexpr double op_unit_value(bool solved,
                                             int status,
                                             double solved_value,
                                             double scheduled,
                                             double off) noexcept
{
  if (solved) {
    return solved_value;
  }
  return status != 0 ? scheduled : off;
}
constexpr double inf_v = std::numeric_limits<double>::infinity();

/// Index of a bus referenced by uid or name (−1: unknown).
[[nodiscard]] int bus_index(const SingleId& id,
                            const std::map<Uid, int>& by_uid,
                            const std::map<std::string, int>& by_name)
{
  if (const auto* u = std::get_if<Uid>(&id)) {
    const auto it = by_uid.find(*u);
    return it == by_uid.end() ? -1 : it->second;
  }
  const auto it = by_name.find(std::get<Name>(id));
  return it == by_name.end() ? -1 : it->second;
}

/// One AC branch of a stage (a line with a reactance).
struct BranchSpec
{
  std::size_t line {};
  int from {0};
  int to {0};
  double r {0.0};  ///< [p.u. on 1 MVA]
  double x {0.0};
  double tap {1.0};
  double shift {0.0};  ///< [rad]
  double b {0.0};  ///< total charging [p.u. on 1 MVA]
  double vkv {1.0};  ///< current base [kV]
  /// the planning's end buses (`from` / `to` are their merged buses
  /// under `ac_check_tie_mode = merge`)
  int orig_from {0};
  int orig_to {0};
};

/// One unit of a stage.
struct UnitSpec
{
  std::size_t gen {};
  int bus {-1};  ///< its AC bus (the merged bus under tie merge)
  int orig_bus {-1};  ///< its planning bus
  double vset {nan_v};  ///< PV set-point (NaN: PQ)
  double qmin {nan_v};
  double qmax {nan_v};
  double smax {nan_v};
  double ratio {0.0};  ///< Q/P of a fixed power factor
  double vmin {nan_v};
  double vmax {nan_v};
  bool vre {false};  ///< variable renewable (type or profile)
  bool solar {false};  ///< PV (type solar / pv)
};

/// One shunt bank of a stage.
struct CapSpec
{
  std::size_t cap {};
  /// calibration: an expandable bank without `q_step` is one step of
  /// its built size
  bool whole {false};
  int bus {-1};
  double q_step {0.0};  ///< signed [MVAr at 1 p.u.]
  int nmax {0};
  bool controlled {false};
  /// `ac_check_shunt_dispatch = auto`: a switched bank without integer
  /// steps dispatched continuously, Q ∈ [0, qmax]·|V|² (an SVC-like
  /// bank holding its bus at the band edge)
  bool continuous {false};
  double qmax {0.0};  ///< signed installed size [MVAr at 1 p.u.]
  double vmin {nan_v};
  double vmax {nan_v};
  /// `reactive_invest`: index of the check's own investment column
  /// (-1: a Capacitor element)
  int dyn {-1};
};

/// Branches, units and shunt banks of a stage: read-only while its
/// blocks are solved (shared by the pool tasks).
struct StageTemplate
{
  std::vector<BranchSpec> branches;
  std::vector<UnitSpec> units;
  std::vector<CapSpec> caps;
  std::vector<double> b_shunt;  ///< bus shunts [p.u. on 1 MVA]
  /// `ac_check_tie_mode = merge`: planning bus → its AC bus (empty: no
  /// merge), and the merged LP ties (planning ends in orig_from / to)
  std::vector<int> bus_map;
  std::vector<acpf::LineBranch> ties;
  /// tie merge: per AC bus, the planning bus with a `reference_theta`
  /// merged into it (−1: none)
  std::vector<int> ref_bus;
  /// per AC bus, its `Bus.voltage` [kV] (0: unset); the LU dump's
  /// physical units (GTOPT_LU_DUMP_DIR), filled only when it is on
  std::vector<double> bus_kv;
  /// the AC bus of planning bus @p i
  [[nodiscard]] int ac_bus(int i) const noexcept
  {
    return (i < 0 || bus_map.empty()) ? i
                                      : bus_map[static_cast<std::size_t>(i)];
  }
};

/// What one block contributes on top of the stage template.
struct BlockData
{
  BlockUid bu {};
  /// scenario and stage of the block (the LU dump label: block uids
  /// repeat across the scenarios / stages solved in parallel)
  ScenarioUid su {};
  StageUid tu {};
  double duration {1.0};
  std::vector<double> p_inj;  ///< scheduled net injection [MW]
  std::vector<double> q_cons;  ///< fixed consumed Q [MVAr]
  std::vector<char> branch_on;
  std::vector<double> loss_dc;  ///< LP loss per branch [MW]
  std::vector<double> flow_dc;  ///< LP flow a → b per branch [MW]
  /// Phase shift per branch [rad]: the template's fixed angle, or the
  /// solved angle α of a controllable PST in this block.
  std::vector<double> shift;
  std::vector<double> rating;  ///< MVA rating per branch (0: none)
  std::vector<char> rating_fallback;  ///< rating from the active limit
  std::vector<char> unit_on;
  std::vector<double> unit_p;
  std::vector<double> unit_pmin;
  std::vector<double> unit_pmax;
  // selection metrics of the DC dispatch
  double demand {0.0};  ///< served demand [MW]
  double vre {0.0};  ///< VRE output [MW]
  double solar {0.0};  ///< PV output [MW]
  double flow_load {0.0};  ///< Σ |f| / rating
  double hour {nan_v};  ///< clock hour of the block start (stage-relative)
  /// calibration: reactive range share of an expandable unit, built
  /// capacity over its capacity bound (1: not expandable or not
  /// calibrating, 0: nothing built — not PV)
  std::vector<double> unit_qscale;
  std::vector<double> unit_built;  ///< built capacity (NaN: fixed unit)
  /// served demand per active `DemandLP` (`ac_check_emit_operating_
  /// points`): element index, P [MW], Q [MVAr]
  std::vector<std::size_t> dem_idx;
  std::vector<double> dem_p;
  std::vector<double> dem_q;
  /// tie merge: scheduled net injection per planning bus [MW] (before
  /// the merge sums it into the AC bus), and the LP flow a → b of each
  /// merged tie (`StageTemplate::ties`)
  std::vector<double> p_sched;
  std::vector<double> tie_flow_dc;
  std::vector<char> tie_on;
  /// merged LP ties: rating [MW] of the loop split
  /// (`tie_cycle_mode = split`, acpf::merged_tie_flows); empty under
  /// `keep` (a loop tie then carries 0).
  std::vector<double> tie_w;
  /// `ac_check_lindistflow = system`: the solved tap of each branch
  /// with an optimised tap (NaN: the template's), and the LP's
  /// LinDistFlow magnitude √w per AC bus (NaN: a DC-zone bus; empty: no
  /// LinDistFlow bus), the `ldf` cold start
  std::vector<double> tap;
  std::vector<double> vm_ldf;
};

struct UnitShare
{
  std::string unit;
  double mw {0.0};
  bool beyond {false};
};

struct QHit
{
  std::string unit;
  std::string bus;
  int side {0};  ///< +1 qmax, −1 qmin, +2/−2 the slack beyond its range
  double q {0.0};  ///< reactive generation of the bus [MVAr]
};

struct LineOverload
{
  std::string line;
  double s_mva {0.0};
  double rating {0.0};
  bool fallback {false};
  double p_mw {0.0};
  double q_mvar {0.0};
};

/// Reactive output of one shunt bank in a block.
struct ShuntQ
{
  std::string cap;
  std::string bus;
  double q_mvar {0.0};  ///< at the solved |V|
  double qmax_mvar {0.0};  ///< installed (signed: < 0 a reactor)
  bool continuous {false};
  double v_pu {1.0};  ///< |V| of its bus
};

/// The AC check of one (scenario, stage, block).
struct BlockReport
{
  ScenarioUid scenario {};
  StageUid stage {};
  BlockUid block {};
  double duration {1.0};
  bool converged {false};
  int iterations {0};
  int islands {0};
  int shunt_rounds {0};
  double seconds {0.0};
  double vmin {inf_v};
  double vmax {-inf_v};
  std::string vmin_bus {};
  std::string vmax_bus {};
  int v_violations {0};
  double v_violation {0.0};  ///< worst |V| beyond a limit [p.u.]
  std::string v_violation_at {};
  double loss_ac {0.0};
  double loss_dc {0.0};
  int overloads {0};
  int fallback_overloads {0};
  double max_loading {0.0};
  std::string overload_line {};
  double slack_mw {0.0};
  double slack_mvar {0.0};
  /// Slack Q above its units' qmax [MVAr] (signed; NaN: no finite limit)
  double slack_q_over {nan_v};
  int q_limited {0};
  int beyond_limits {0};
  std::vector<UnitShare> shares {};
  std::vector<QHit> q_hits {};
  std::vector<LineOverload> overload_list {};
  std::string message {};
  /// AC-infeasible block (Newton failed): the largest |P|/|Q| mismatch
  /// [MW / MVAr] of the best iterate and its bus (`vmin` / `vmin_bus`
  /// then describe that iterate)
  double mismatch {0.0};
  std::string mismatch_bus {};
  /// `reactive_candidates`: shunt MVAr per bus (name) that makes the
  /// block AC-feasible with |V| ≥ vmin (empty: none found / not asked)
  std::vector<std::pair<std::string, double>> reactive {};
  /// buses of `reactive` at a fixed-|V| (slack) bus: emitted as fixed
  /// banks, since a voltage band cannot switch them
  std::vector<std::string> reactive_fixed {};
  bool reactive_ok {false};
  bool warm {false};  ///< had a warm start (maybe redone flat)
  bool fallback {false};  ///< the warm start was redone from flat
  bool dc_start {false};  ///< started from the DC angles
  bool dc_fallback {false};  ///< the DC start was redone from flat
  int wasted_iterations {0};  ///< Newton iterations of a discarded start
  /// Newton solutions rejected as a low-voltage branch (every start)
  int low_voltage {0};
  /// Q of each shunt bank in service [MVAr]
  std::vector<ShuntQ> shunts {};
};

/// Solved point of one block, kept for outputs and the derate step.
struct BlockSolution
{
  bool converged {false};
  std::vector<acpf::Complex> v;  ///< per bus (NaN: not solved)
  std::vector<acpf::Complex> s_from;  ///< per branch, terminal [MVA]
  std::vector<acpf::Complex> s_to;
  std::vector<double> isq;
  std::vector<double> loss;
  /// `voltage_rows`: (global bus, AC |V|, (global bus j, ∂|V|/∂P_j,
  /// ∂|V|/∂Q_j) per MW / MVAr) of the buses out of their band
  std::vector<
      std::tuple<int, double, std::vector<std::tuple<int, double, double>>>>
      vrows;
  /// calibration: reactive injection [MVAr] of each virtual SVC (NaN:
  /// not applied — a PV / slack bus, or the island did not converge)
  std::vector<double> svc_q;
  // the operating point (`ac_check_emit_operating_points`; NaN / −1
  // where the power flow did not reach)
  std::vector<double> unit_p;  ///< per template unit, AC P [MW]
  std::vector<double> unit_q;  ///< per template unit, Q [MVAr]
  std::vector<double> bus_b;  ///< per bus, total shunt [MVAr at 1 p.u.]
  std::vector<char> bus_slack;  ///< per bus, 1 = the island's slack
  std::vector<int> cap_steps;  ///< per template bank, switched steps
  /// tie merge: AC flow a → b of each merged tie [MW], from the bus
  /// balance of its planning buses (NaN: its group did not converge)
  std::vector<double> tie_p;
};

/// A virtual SVC of the calibration: bus index, held |V| [p.u.].
using Svc = std::pair<int, double>;

using Key = std::tuple<std::size_t, ScenarioUid, StageUid, BlockUid>;

/// The derate iteration state.
struct DerateState
{
  std::map<Key, double> limit;  ///< derated active limit [MW]
  std::map<Key, double> loss;  ///< booked AC − DC loss [MW]
  std::map<ColIndex, std::pair<double, double>> col_base;
  std::map<RowIndex, std::pair<double, double>> row_base;
  std::map<RowIndex, double> row_shift;
  std::map<Key, double> rating;  ///< S rating of each derated limit
  std::map<Key, int> recv;  ///< receiving bus of each booked loss
  /// `tangent` loss update: marginal loss factor [MW/MW of |f|] booked
  /// at the receiving bus, and the original balance coefficients
  std::map<Key, double> slope;
  std::map<Key, double> sign;  ///< direction (±1) of the anchor LP flow
  std::map<std::pair<RowIndex, ColIndex>, double> coef_base;
  /// `voltage_rows`: the live voltage row of each (bus, block) and its
  /// bounds
  std::map<Key, std::tuple<RowIndex, double, double>> vrow;
  /// `voltage_row_cost` > 0: the deficit column of each live row
  std::map<Key, ColIndex> vslack;
  /// soft rows: the priced overshoot past the row's other band edge (a
  /// bank, a floor or a rolled-back state may push it there): a soft row
  /// never makes the LP infeasible
  std::map<Key, ColIndex> vexcess;
  /// `reactive_invest`: per live row, its (bus, ∂|V|/∂Q) by |∂|V|/∂Q|
  /// (largest first) and whether it asks for a higher |V|
  std::map<Key, std::pair<std::vector<std::pair<int, double>>, bool>> vsites;
};

struct CheckResult
{
  std::vector<BlockReport> reports;
  int nr_iterations {0};  ///< Newton iterations, discarded starts too
  int warm_starts {0};
  int fallbacks {0};
  int dc_starts {0};
  int dc_fallbacks {0};
  int low_voltage {0};
  /// per (line, scenario, stage, block): (S rating, Q_AC, P_AC, AC − DC
  /// loss, receiving bus index, AC loss, LP flow a → b, `loss_factors`
  /// booked slope [MW per MW of |f|], NaN for the other loss updates)
  std::map<
      Key,
      std::tuple<double, double, double, double, int, double, double, double>>
      lines;
  /// `voltage_rows` per (bus, scenario, stage, block): (AC |V|, vmin,
  /// vmax, sensitivity terms)
  std::map<Key,
           std::tuple<double,
                      double,
                      double,
                      std::vector<std::tuple<int, double, double>>>>
      vrows;
};

/// Newton LU work of one pool task (or of a whole check).
struct LuTally
{
  long analyses {0};
  long factors {0};
  long refactors {0};
  long repivots {0};
  long solves {0};
  long dense {0};
  std::size_t jac_nnz {0};
  std::size_t fill_nnz {0};
  std::size_t task_bytes {0};
  double factor_s {0.0};
  double solve_s {0.0};

  void add(const auto& ws)
  {
    std::size_t bytes = 0;
    for (const auto& [key, nw] : ws.newton) {
      analyses += nw.analyses;
      factors += nw.factors;
      refactors += nw.refactors;
      repivots += nw.repivots;
      solves += nw.solves;
      dense += nw.dense_fallbacks;
      jac_nnz = std::max(jac_nnz, nw.jac_nnz);
      fill_nnz = std::max(fill_nnz, nw.fill_nnz);
      bytes += nw.peak_bytes;
      factor_s += nw.factor_seconds;
      solve_s += nw.solve_seconds;
      if (nw.numeric) {
        factor_s += nw.numeric->stats().factor_seconds;
        solve_s += nw.numeric->stats().solve_seconds;
      }
    }
    task_bytes = std::max(task_bytes, bytes);
  }
  void merge(const LuTally& o)
  {
    analyses += o.analyses;
    factors += o.factors;
    refactors += o.refactors;
    repivots += o.repivots;
    solves += o.solves;
    dense += o.dense;
    jac_nnz = std::max(jac_nnz, o.jac_nnz);
    fill_nnz = std::max(fill_nnz, o.fill_nnz);
    task_bytes = std::max(task_bytes, o.task_bytes);
    factor_s += o.factor_s;
    solve_s += o.solve_s;
  }
};

/// Per-task solver workspace: one `acpf::Workspace` per island (keyed
/// by its first bus), so the blocks of a task reuse the spanning tree,
/// the admittance structure, the Newton order and LU analysis of the
/// same topology (rebuilt when it changes) and, after the first block,
/// solve without heap allocations.
struct AcWorkspace
{
  std::map<int, acpf::Workspace> solvers;
  /// the Newton LU cache per island (same keys)
  std::map<int, acpf::NewtonWorkspace> newton;
  sparse_lu::Backend backend {sparse_lu::Backend::builtin};
  sparse_lu::Options lu {};
  sparse_lu::SymbolicCache* symbolics {nullptr};  ///< shared by the tasks

  [[nodiscard]] acpf::NewtonWorkspace& newton_ws(int key)
  {
    auto [it, fresh] = newton.try_emplace(key, backend, lu);
    if (fresh) {
      it->second.symbolic_cache = symbolics;
    }
    return it->second;
  }

  /// The power-flow workspace of island @p key; its Newton linear
  /// algebra is `newton_ws(key)` (passed through `Options::workspace`).
  [[nodiscard]] acpf::Workspace& solver(int key)
  {
    return solvers.try_emplace(key, backend).first->second;
  }
};

/// One (scenario, stage) of a check: its template, block data and the
/// per-block result slots the pool tasks write (one slot each).
struct StageJob
{
  const ScenarioLP* scenario {nullptr};
  const StageLP* stage {nullptr};
  StageTemplate tpl {};
  std::vector<BlockData> data {};
  std::vector<std::size_t> run {};  ///< blocks to solve, in order
  std::vector<BlockSolution> sols {};
  std::vector<BlockReport> reps {};
};

/// A rated line in an unchecked block (`ac_check_subset_apply`).
struct ExtendEntry
{
  Key key {};
  double rating {0.0};
  double flow {0.0};
  int recv {0};
};

/// Selection metrics of a block, from the DC dispatch.
struct BlockMetric
{
  ScenarioUid su {};
  StageUid tu {};
  BlockUid bu {};
  double demand {0.0};
  double vre {0.0};
  double solar {0.0};
  double flow_load {0.0};
  double hour {0.0};
};

/// One (block, selector) pick of `ac_check_blocks = selected`.
struct SelectionRow
{
  ScenarioUid su {};
  StageUid tu {};
  BlockUid bu {};
  std::string selector {};
  int rank {0};  ///< 1 = the extreme block of the selector
  double value {0.0};  ///< the selector's metric of the block
};

/// The picks of every selector in every group (a (scenario, stage), or
/// the whole horizon): top-k by the metric, ties by (scenario, stage,
/// block) uid; `hours` / `uids` take every matching block.
[[nodiscard]] std::vector<SelectionRow> select_rows(
    const std::map<std::pair<ScenarioUid, StageUid>,
                   std::vector<const BlockMetric*>>& groups,
    bool has_solar,
    const AcCheckConfig& cfg)
{
  using enum AcBlockSelector;
  std::vector<SelectionRow> rows;
  const auto order = [](const BlockMetric* m)
  { return std::tuple {m->su, m->tu, m->bu}; };
  for (const auto& [g, members] : groups) {
    std::ignore = g;
    for (std::size_t i = 0; i < cfg.selectors.size(); ++i) {
      const auto sel = cfg.selectors[i];
      const auto& name = cfg.selector_names[i];
      const auto add = [&](const BlockMetric* m, int rank, double value)
      {
        rows.push_back({
            .su = m->su,
            .tu = m->tu,
            .bu = m->bu,
            .selector = name,
            .rank = rank,
            .value = value,
        });
      };
      if (sel == hours || sel == uids) {
        auto picks = members;
        std::ranges::sort(picks, {}, order);
        int rank = 0;
        for (const auto* m : picks) {
          const int h = static_cast<int>(std::floor(m->hour + 1e-9)) % 24;
          const bool hit = sel == hours
              ? std::ranges::find(cfg.block_hours, h) != cfg.block_hours.end()
              : std::ranges::find(cfg.block_uids, m->bu.value())
                  != cfg.block_uids.end();
          if (hit) {
            add(m, ++rank, sel == hours ? m->hour : 0.0);
          }
        }
        continue;
      }
      const auto metric = [&](const BlockMetric* m)
      {
        switch (sel) {
          case peak_demand:
          case min_demand:
            return m->demand;
          case peak_net_demand:
          case min_net_demand:
            return m->demand - m->vre;
          case solar_peak:
            return has_solar ? m->solar : m->vre;
          case max_flow:
            return m->flow_load;
          default:
            return 0.0;
        }
      };
      const bool lowest = sel == min_demand || sel == min_net_demand;
      auto picks = members;
      std::ranges::sort(picks,
                        [&](const BlockMetric* a, const BlockMetric* b)
                        {
                          const double va = metric(a);
                          const double vb = metric(b);
                          if (va != vb) {
                            return lowest ? va < vb : va > vb;
                          }
                          return order(a) < order(b);
                        });
      const auto k = std::min(
          picks.size(), static_cast<std::size_t>(cfg.blocks_per_selector));
      for (std::size_t r = 0; r < k; ++r) {
        add(picks[r], static_cast<int>(r) + 1, metric(picks[r]));
      }
    }
  }
  return rows;
}

/// Dense Gaussian elimination with partial pivoting: solves a·x = b in
/// place (`b` becomes x); false when singular.  Row-major n×n `a`.
template<typename T>
[[nodiscard]] bool dense_solve(std::vector<T>& a,
                               std::vector<T>& b,
                               std::size_t n)
{
  for (std::size_t c = 0; c < n; ++c) {
    std::size_t p = c;
    double best = std::abs(a[(c * n) + c]);
    for (std::size_t r = c + 1; r < n; ++r) {
      if (const double v = std::abs(a[(r * n) + c]); v > best) {
        best = v;
        p = r;
      }
    }
    if (!(best > 1e-300)) {
      return false;
    }
    if (p != c) {
      for (std::size_t k = 0; k < n; ++k) {
        std::swap(a[(p * n) + k], a[(c * n) + k]);
      }
      std::swap(b[p], b[c]);
    }
    const T piv = a[(c * n) + c];
    for (std::size_t r = c + 1; r < n; ++r) {
      const T f = a[(r * n) + c] / piv;
      if (f == T {}) {
        continue;
      }
      for (std::size_t k = c; k < n; ++k) {
        a[(r * n) + k] -= f * a[(c * n) + k];
      }
      b[r] -= f * b[c];
    }
  }
  for (std::size_t c = n; c-- > 0;) {
    T acc = b[c];
    for (std::size_t k = c + 1; k < n; ++k) {
      acc -= a[(c * n) + k] * b[k];
    }
    b[c] = acc / a[(c * n) + c];
  }
  return true;
}

/// The AC operating points of the checked blocks
/// (`ac_check_emit_operating_points`), one row list per element class,
/// keyed by (scenario, stage, block, planning uid): the hand-off to
/// gtopt-stability (integration review §4.5).
struct OperatingPoints
{
  struct Key3
  {
    int scenario {0};
    int stage {0};
    int block {0};
  };
  struct Bus
  {
    Key3 k;
    Uid uid {};
    double vm {nan_v};  ///< [p.u.]
    double va {nan_v};  ///< [rad]
    bool slack {false};
    double b_mvar {nan_v};  ///< total shunt incl. switched banks
  };
  struct Gen
  {
    Key3 k;
    Uid uid {};
    int status {0};  ///< 1 in service and committed
    double p {nan_v};  ///< [MW] incl. its share of the AC slack
    double q {nan_v};  ///< [MVAr]
    double vset {nan_v};  ///< [p.u.] (NaN: PQ unit)
  };
  struct Dem
  {
    Key3 k;
    Uid uid {};
    double p {0.0};  ///< served [MW]
    double q {0.0};  ///< [MVAr]
  };
  struct Line
  {
    Key3 k;
    Uid uid {};
    bool in_service {false};
    double tap {1.0};
    double shift_deg {0.0};
    double p_lp {nan_v};  ///< the LP (DC) flow a → b [MW]
    double p_ac {nan_v};  ///< the AC flow at the a end [MW]
    double q_ac {nan_v};  ///< [MVAr]
  };
  struct Cap
  {
    Key3 k;
    Uid uid {};
    int steps {0};
    double q_mvar {0.0};  ///< switched size at 1 p.u.
  };
  /// a DC link (no AC branch): the LP's injections at its two ends
  /// [MW], loss included (p_a + p_b = −loss)
  struct DcLink
  {
    Key3 k;
    Uid uid {};
    Uid bus_a {};
    Uid bus_b {};
    double p_a {0.0};
    double p_b {0.0};
  };
  struct Meta
  {
    Key3 k;
    bool converged {false};
    double f_base {nan_v};  ///< [Hz] (`model_options.f_base`; NaN: unset)
    std::string network;  ///< "sha256:<hex>" of the stage
  };
  std::vector<Bus> bus;
  std::vector<Gen> generator;
  std::vector<Dem> demand;
  std::vector<Line> line;
  std::vector<Cap> capacitor;
  std::vector<DcLink> dclink;
  std::vector<Meta> meta;
};

class AcChecker
{
public:
  AcChecker(SystemLP& system, const AcCheckConfig& cfg)
      : m_system_(system)
      , m_cfg_(cfg)
      , m_system_ldf_(cfg.lindistflow == AcCheckLindistflow::system
                      && system.options().use_lindistflow())
      // the Newton unknowns are about 2 per bus
      , m_backend_(
            cfg.linear_auto
                ? sparse_lu::choose_auto(
                      2 * static_cast<int>(system.elements<BusLP>().size()),
                      pool_threads(cfg))
                : cfg.linear_solver)
  {
    const auto& buses = m_system_.elements<BusLP>();
    for (const auto& bus : buses) {
      m_by_uid_[bus.uid()] = static_cast<int>(m_buses_.size());
      m_by_name_[bus.bus().name] = static_cast<int>(m_buses_.size());
      m_buses_.push_back(&bus);
    }
    // `ac_check_slack_buses`: the rank of each listed bus (a name, else
    // a uid); the slack of an island is its listed bus of lowest rank
    m_slack_rank_.assign(m_buses_.size(), -1);
    for (int rank = 0; const auto& item : cfg.slack_buses) {
      int bi = -1;
      if (const auto it = m_by_name_.find(item); it != m_by_name_.end()) {
        bi = it->second;
      } else {
        Uid uid {};
        const auto* const end = item.data() + item.size();
        if (const auto [ptr, ec] = std::from_chars(item.data(), end, uid);
            ec == std::errc {} && ptr == end)
        {
          if (const auto u = m_by_uid_.find(uid); u != m_by_uid_.end()) {
            bi = u->second;
          }
        }
      }
      if (bi < 0) {
        SPDLOG_WARN("AC check: ac_check_slack_buses: no bus '{}' (ignored)",
                    item);
        continue;
      }
      if (m_slack_rank_[static_cast<std::size_t>(bi)] < 0) {
        m_slack_rank_[static_cast<std::size_t>(bi)] = rank++;
      }
    }
  }

  CheckResult check(const DerateState* st, bool store)
  {
    const auto t_sol = std::chrono::steady_clock::now();
    if (store && m_cfg_.emit_operating_points) {
      m_ops_ = {};  // the last storing check is the final point
    }
    const auto& li = m_system_.linear_interface();
    const auto view = li.get_col_sol();
    std::vector<double> sol(view.size());
    for (std::size_t i = 0; i < sol.size(); ++i) {
      sol[i] = view[ColIndex {static_cast<int>(i)}];
    }
    m_t_prepare_ +=
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t_sol)
            .count();
    const bool subset = m_cfg_.blocks == AcCheckBlocks::selected;
    if (subset && !m_selection_done_) {
      select_blocks(sol);
    }
    m_selection_done_ = true;
    const bool extend = subset && m_cfg_.subset_apply != AcSubsetApply::checked;
    CheckResult res;
    std::vector<ExtendEntry> unchecked;
    m_seed_v_.clear();
    m_seed_scenario_ = m_system_.scene().scenarios().front().uid();
    // (scenario, stage) jobs are solved in windows of about
    // `window_blocks` blocks, so the per-block data and solutions of a
    // long horizon are never all in memory; the reduction runs in the
    // job order, whatever the window and the thread count
    const std::size_t window_blocks = 512;
    std::vector<StageJob> window;
    std::size_t pending = 0;
    using clock = std::chrono::steady_clock;
    const auto since = [](clock::time_point t)
    { return std::chrono::duration<double>(clock::now() - t).count(); };
    m_pool_tasks_ = 0;
    const auto flush = [&]
    {
      auto t = clock::now();
      solve_jobs(window);
      m_t_pool_ += since(t);
      t = clock::now();
      for (auto& job : window) {
        for (const auto& r : job.reps) {
          m_t_blocks_ += r.seconds;
        }
        reduce(job, store, res);
      }
      m_t_reduce_ += since(t);
      window.clear();
      pending = 0;
    };
    for (const auto& scenario : m_system_.scene().scenarios()) {
      for (const auto& stage : m_system_.phase().stages()) {
        const auto tt = clock::now();
        StageJob job {
            .scenario = &scenario,
            .stage = &stage,
            .tpl = stage_template(stage),
        };
        m_t_prepare_ += since(tt);
        if (job.tpl.branches.empty()) {
          warn_once("no AC line (a line with a reactance): nothing to check");
          continue;
        }
        const auto tp = clock::now();
        prepare(job, sol, st, subset, extend, unchecked);
        m_t_prepare_ += since(tp);
        pending += job.run.size();
        window.push_back(std::move(job));
        if (pending >= window_blocks) {
          flush();
        }
      }
      if (seeding() && scenario.uid() == m_seed_scenario_) {
        flush();  // the seed scenario first: it starts the others
      }
    }
    flush();
    if (extend) {
      extend_derates(unchecked, res);
    }
    return res;
  }

  /// Rows of `ac_check_selected_blocks_*.csv` (empty under `all`).
  [[nodiscard]] const OperatingPoints& operating_points() const noexcept
  {
    return m_ops_;
  }

  [[nodiscard]] const std::vector<SelectionRow>& selection() const noexcept
  {
    return m_selection_rows_;
  }
  [[nodiscard]] int horizon_blocks() const noexcept
  {
    return m_horizon_blocks_;
  }

  /// Max change [MW] of the targets of `res` (derated limits, booked
  /// losses) against the ones applied in `st` (the derate stop test).
  [[nodiscard]] static double derate_change(const CheckResult& res,
                                            const DerateState& st,
                                            bool monotone = false,
                                            bool tangent = false)
  {
    double change = 0.0;
    for (const auto& [key, val] : res.lines) {
      const auto& [rating, q_ac, p_ac, dloss, recv, l_ac, f_dc, lf] = val;
      const auto [t_const, t_slope] =
          loss_targets(dloss, l_ac, f_dc, lf, tangent);
      const auto lit = st.loss.find(key);
      change = std::max(
          change,
          std::abs(t_const - (lit == st.loss.end() ? 0.0 : lit->second)));
      if (tangent) {
        const auto sit = st.slope.find(key);
        change = std::max(
            change,
            std::abs(t_slope - (sit == st.slope.end() ? 0.0 : sit->second))
                * std::abs(f_dc));
      }
      if (rating > 0.0) {
        const auto pit = st.limit.find(key);
        change = std::max(
            change,
            std::abs(target_limit(key, rating, q_ac, st, monotone)
                     - (pit == st.limit.end() ? rating : pit->second)));
      }
    }
    return change;
  }

  /// The AC target of a line limit: the MVA rating less the reactive
  /// flow; with `monotone`, never less derated than the applied one
  /// (the derating δ = rating − limit never shrinks).
  [[nodiscard]] static double target_limit(const Key& key,
                                           double rating,
                                           double q_ac,
                                           const DerateState& st,
                                           bool monotone)
  {
    double target = derated(rating, q_ac);
    if (monotone) {
      const auto pit = st.limit.find(key);
      const auto rit = st.rating.find(key);
      if (pit != st.limit.end() && rit != st.rating.end()) {
        target = std::min(target, rating - (rit->second - pit->second));
      }
    }
    return target;
  }

  /// Booked loss targets (constant [MW], slope [MW per MW of |f|]):
  /// `constant` books L_AC − L_DC; `tangent` books c·|f| − L_AC with
  /// c = (2 L_AC − L_DC) / |f0|, so the LP loss plus the booking is
  /// the tangent R(2 f0 |f| − f0²) of the AC loss at the LP flow f0;
  /// `loss_factors` books the slope `lf` of the AC point (reduce) with
  /// the constant that keeps L_AC exact at f0.  A line without LP
  /// losses books the constant only (a slope in the signed flow would
  /// go negative at small or reversed flows).
  [[nodiscard]] static std::pair<double, double> loss_targets(
      double dloss, double l_ac, double f_dc, double lf, bool tangent) noexcept
  {
    const double af = std::abs(f_dc);
    if (!tangent || af < 1e-3) {
      return {dloss, 0.0};
    }
    // no LP loss on the line: a booking linear in the signed flow,
    // c·s·f + (L_AC − c|f0|), is the whole loss there and turns negative
    // (phantom generation) at small or reversed flows for any c > 0:
    // only the constant is safe
    const double l_dc = l_ac - dloss;
    if (!(l_dc > 1e-9)) {
      return {dloss, 0.0};
    }
    // the LP's own loss slope ≈ L_DC/|f0|; a loss factor below 0 (an
    // LP secant steeper than the AC tangent) would reward flow (phantom
    // loss arbitrage): clamp at 0 and keep L_AC exact at f0
    const double c = !std::isnan(lf)
        ? std::max(lf, 0.0)
        : std::max(((2.0 * l_ac) - l_dc) / af, 0.0);
    return {dloss - (c * af), c};
  }

  [[nodiscard]] static double derated(double rating, double q_ac) noexcept
  {
    return std::sqrt(std::max((rating * rating) - (q_ac * q_ac), 0.0));
  }

  /// Move the applied limits / losses of `st` towards the targets of
  /// `res` by `step` ∈ (0, 1] (1 = full step); returns the max change.
  static double derate_update(const CheckResult& res,
                              DerateState& st,
                              double step,
                              bool monotone = false,
                              bool tangent = false)
  {
    double change = 0.0;
    for (const auto& [key, val] : res.lines) {
      const auto& [rating, q_ac, p_ac, dloss, recv, l_ac, f_dc, lf] = val;
      {
        const auto [t_const, t_slope] =
            loss_targets(dloss, l_ac, f_dc, lf, tangent);
        auto [it, fresh] = st.loss.try_emplace(key, 0.0);
        const double nv = it->second + (step * (t_const - it->second));
        change = std::max(change, std::abs(nv - it->second));
        it->second = nv;
        st.recv[key] = recv;
        if (tangent) {
          auto [sit, sfresh] = st.slope.try_emplace(key, 0.0);
          const double ns = sit->second + (step * (t_slope - sit->second));
          change =
              std::max(change, std::abs(ns - sit->second) * std::abs(f_dc));
          sit->second = ns;
          st.sign[key] = f_dc >= 0.0 ? 1.0 : -1.0;
        }
      }
      if (!(rating > 0.0)) {
        continue;
      }
      const double target = target_limit(key, rating, q_ac, st, monotone);
      auto [it, fresh] = st.limit.try_emplace(key, rating);
      const double nv = it->second + (step * (target - it->second));
      change = std::max(change, std::abs(nv - it->second));
      it->second = nv;
      st.rating[key] = rating;
    }
    return change;
  }

  /// Move `st` back towards `from` (the last solved state): every
  /// target v becomes from + w·(v − from); a key new in `st` moves from
  /// its neutral value (the rating, no loss, no slope).
  static void blend_back(const DerateState& from, DerateState& st, double w)
  {
    const auto mix = [w](auto& to, const auto& fr, auto neutral)
    {
      for (auto& [key, v] : to) {
        const auto it = fr.find(key);
        const double f = it != fr.end() ? it->second : neutral(key);
        v = f + (w * (v - f));
      }
    };
    mix(st.limit,
        from.limit,
        [&](const Key& k)
        {
          const auto it = st.rating.find(k);
          return it != st.rating.end() ? it->second : 0.0;
        });
    mix(st.loss, from.loss, [](const Key&) { return 0.0; });
    mix(st.slope, from.slope, [](const Key&) { return 0.0; });
  }

  /// Set the LP bounds of every derated limit and booked loss of `st`
  /// (from the original bounds, so applying is idempotent).
  void derate_apply(DerateState& st)
  {
    auto& li = m_system_.linear_interface();
    const auto& lines = m_system_.elements<LineLP>();
    const auto base_row = [&](RowIndex row) -> const std::pair<double, double>&
    {
      auto [bit, fresh] = st.row_base.try_emplace(row);
      if (fresh) {
        bit->second = {li.get_row_low()[row], li.get_row_upp()[row]};
      }
      return bit->second;
    };
    const auto finite = [&](double v)
    {
      return std::abs(v) < std::min(li.infinity(), LinearProblem::DblMax / 2);
    };
    std::map<RowIndex, double> shift;
    for (const auto& [row, old] : st.row_shift) {
      shift.try_emplace(row, 0.0);
    }
    // rows / columns set by this state; every other one the derate ever
    // changed goes back to its base (a rolled-back state)
    std::set<RowIndex> rows_set;
    std::set<ColIndex> cols_set;
    for (const auto& [key, dloss] : st.loss) {
      const auto& [li_idx, su, tu, bu] = key;
      const auto* sc = find_scenario(su);
      const auto* sg = find_stage(tu);
      const auto rit = st.recv.find(key);
      if (sc == nullptr || sg == nullptr || rit == st.recv.end()) {
        continue;
      }
      const auto& rows =
          m_buses_[static_cast<std::size_t>(rit->second)]->balance_rows_at(*sc,
                                                                           *sg);
      if (const auto brow = rows.find(bu); brow != rows.end()) {
        shift[brow->second] += dloss;
      }
    }
    // tangent loss factors: −c on the |f| columns of the receiving bus
    std::map<std::pair<RowIndex, ColIndex>, double> coef;
    for (const auto& [key, c] : st.slope) {
      const auto& [li_idx, su, tu, bu] = key;
      const auto* sc = find_scenario(su);
      const auto* sg = find_stage(tu);
      const auto rit = st.recv.find(key);
      if (sc == nullptr || sg == nullptr || rit == st.recv.end()) {
        continue;
      }
      const auto& rows =
          m_buses_[static_cast<std::size_t>(rit->second)]->balance_rows_at(*sc,
                                                                           *sg);
      const auto brow = rows.find(bu);
      if (brow == rows.end()) {
        continue;
      }
      const auto& line = m_system_.elements<LineLP>()[li_idx];
      for (const auto* h :
           {&line.flowp_cols_at(*sc, *sg), &line.flown_cols_at(*sc, *sg)})
      {
        if (const auto fit = h->find(bu); fit != h->end()) {
          coef[{brow->second, fit->second}] -= c;
        }
      }
      // a signed flow column: |f| = ±f by the direction of the anchor
      if (const auto fit = line.flows_cols_at(*sc, *sg).find(bu);
          fit != line.flows_cols_at(*sc, *sg).end())
      {
        const auto sit = st.sign.find(key);
        const double sg_f = sit == st.sign.end() ? 1.0 : sit->second;
        coef[{brow->second, fit->second}] -= c * sg_f;
      }
    }
    for (const auto& [key, plim] : st.limit) {
      const auto& [li_idx, su, tu, bu] = key;
      const auto* sc = find_scenario(su);
      const auto* sg = find_stage(tu);
      if (sc == nullptr || sg == nullptr) {
        continue;
      }
      const auto& line = lines[li_idx];
      const double rating = st.rating[key];
      bool done = false;
      if (const auto ccol = line.capacity_col_at(*sg)) {
        // an expandable line: the capacity rows C − f ≥ 0 become
        // C − f ≥ δ, δ = C* − limit at the built C* (`rating`), so
        // further expansion still relieves the line; `tangent`: the
        // first-order row a·C − f ≥ a·C* − P_max of P_max(C) =
        // √(C² − Q²) at fixed Q, a = C*/P_max (= dP_max/dC), whose
        // dual prices the MVA rating
        const bool mva_tan = m_cfg_.mva_update == AcMvaUpdate::tangent
            && plim > 1e-6 && li.supports_set_coeff();
        const double a = mva_tan ? std::clamp(rating / plim, 1.0, 4.0) : 1.0;
        const double delta = (a * rating) - plim;
        for (const auto* h : {&line.capacityp_rows_at(*sc, *sg),
                              &line.capacityn_rows_at(*sc, *sg)})
        {
          if (const auto hit = h->find(bu); hit != h->end()) {
            const auto& [lo, up] = base_row(hit->second);
            li.set_row_bounds(hit->second, lo + delta, up);
            rows_set.insert(hit->second);
            if (mva_tan) {
              const std::pair<RowIndex, ColIndex> rc {hit->second, *ccol};
              auto [bit, fresh] = st.coef_base.try_emplace(rc, 0.0);
              if (fresh) {
                bit->second = li.get_coeff(rc.first, rc.second);
              }
              coef[rc] += (a - 1.0) * bit->second;
            }
            done = true;
          }
        }
        if (done) {
          continue;
        }
      }
      const auto bound = [&](ColIndex col, bool lower)
      {
        auto [bit, bfresh] = st.col_base.try_emplace(col);
        if (bfresh) {
          bit->second = {li.get_col_low()[col], li.get_col_upp()[col]};
        }
        const auto [lo, up] = bit->second;
        cols_set.insert(col);
        if (lower) {
          li.set_col_low(col, std::max(lo, -plim));
        } else {
          li.set_col_upp(col, std::min(up, plim));
        }
      };
      for (const auto* h :
           {&line.flowp_cols_at(*sc, *sg), &line.flown_cols_at(*sc, *sg)})
      {
        if (const auto fit = h->find(bu); fit != h->end()) {
          bound(fit->second, false);
          done = true;
        }
      }
      if (const auto fit = line.flows_cols_at(*sc, *sg).find(bu);
          fit != line.flows_cols_at(*sc, *sg).end())
      {
        bound(fit->second, false);
        bound(fit->second, true);
        done = true;
      }
      if (!done) {
        warn_once(std::format(
            "line '{}': no aggregate flow column to derate (segment loss "
            "mode); only its losses are booked",
            line.line().name));
      }
    }
    // every coefficient ever changed is reset from its base (an entry
    // that left the state goes back to the original coefficient)
    for (const auto& [rc, base] : st.coef_base) {
      coef.try_emplace(rc, 0.0);
    }
    for (const auto& [rc, dc] : coef) {
      auto [bit, fresh] = st.coef_base.try_emplace(rc, 0.0);
      if (fresh) {
        bit->second = li.get_coeff(rc.first, rc.second);
      }
      li.set_coeff(rc.first, rc.second, bit->second + dc);
    }
    for (const auto& [row, d] : shift) {
      const auto& [lo, up] = base_row(row);
      li.set_row_bounds(
          row, finite(lo) ? lo + d : lo, finite(up) ? up + d : up);
      rows_set.insert(row);
    }
    st.row_shift = std::move(shift);
    for (const auto& [row, b] : st.row_base) {
      if (!rows_set.contains(row)) {
        li.set_row_bounds(row, b.first, b.second);
      }
    }
    for (const auto& [col, b] : st.col_base) {
      if (!cols_set.contains(col)) {
        li.set_col_low(col, b.first);
        li.set_col_upp(col, b.second);
      }
    }
  }

  /// The line capacity columns and their solved values (the plan a
  /// rollback restores).
  [[nodiscard]] std::vector<std::pair<ColIndex, double>> plan_cols() const
  {
    const auto sol = m_system_.linear_interface().get_col_sol();
    std::vector<std::pair<ColIndex, double>> plan;
    for (const auto& line : m_system_.elements<LineLP>()) {
      for (const auto& stage : m_system_.phase().stages()) {
        if (const auto c = line.capacity_col_at(stage)) {
          plan.emplace_back(*c, sol[*c]);
        }
      }
    }
    return plan;
  }

  /// Fix the line capacity columns at `plan`.
  void fix_plan(const std::vector<std::pair<ColIndex, double>>& plan)
  {
    auto& li = m_system_.linear_interface();
    for (const auto& [c, v] : plan) {
      li.set_col_low(c, v);
      li.set_col_upp(c, v);
    }
  }

  /// Fix every line capacity column at its solved value (`freeze`).
  int freeze_investment()
  {
    auto& li = m_system_.linear_interface();
    const auto sol = li.get_col_sol();
    int n = 0;
    for (const auto& line : m_system_.elements<LineLP>()) {
      for (const auto& stage : m_system_.phase().stages()) {
        if (const auto c = line.capacity_col_at(stage)) {
          const double v = sol[*c];
          li.set_col_low(*c, v);
          li.set_col_upp(*c, v);
          ++n;
        }
      }
    }
    return n;
  }

  /// `capacity_cuts`: an expandable line whose AC MVA flow exceeds its
  /// built capacity in a block gets C ≥ S_AC (within its bounds); the
  /// bounds only rise, so the investment is monotone.  Returns the
  /// number of bounds raised.
  /// `voltage_rows`: one linear row per (bus, block) of `res.vrows`,
  /// Σ_j ∂|V|/∂P_j·(Σ units P − Σ demand P) + ∂|V|/∂Q_j·(Q_cap − Σ
  /// demand Q + Σ PQ unit Q) ∈
  /// [vmin − V⁰ + a·x⁰, vmax − V⁰ + a·x⁰] at the current LP point x⁰
  /// (a capacitor bank's Q is its capacity column at 1 p.u.; a demand's
  /// Q follows its P at qload / lmax or its power factor, a PQ unit's at
  /// its power factor; PV units' Q is free).  A row of
  /// the same (bus, block) from an earlier AC point is released (free
  /// bounds).  Returns the rows added.
  int voltage_rows(const CheckResult& res, DerateState& st)
  {
    if (m_cfg_.reactive_invest) {
      // the support the reactive candidates sized at an AC-infeasible
      // (or out-of-band) block becomes an investment column; at an
      // AC-infeasible block made feasible by it (no voltage row to ask
      // for it there) its size, on top of what is built, is a floor
      const auto x = m_system_.linear_interface().get_col_sol();
      for (const auto& r : res.reports) {
        const auto* sg = find_stage(r.stage);
        const auto blk = std::tuple {r.scenario, r.stage, r.block};
        if (r.converged) {
          // the block has an AC solution: a floor it set follows the
          // support its banks dispatch there (size at 1 p.u.), and goes
          // once a plan no longer needs it
          std::map<std::string_view, double> used;
          for (const auto& sh : r.shunts) {
            used[sh.cap] =
                std::abs(sh.q_mvar) / std::max(sh.v_pu * sh.v_pu, 0.25);
          }
          for (auto& dc : m_dyn_) {
            const auto fit = dc.floors.find(blk);
            if (fit == dc.floors.end()) {
              continue;
            }
            const auto uit = used.find(dc.name);
            if (uit == used.end() || !(uit->second > 1e-6)) {
              dc.floors.erase(fit);
            } else {
              fit->second = uit->second;
            }
          }
        }
        for (const auto& [name, mvar] : r.reactive) {
          const auto it = m_by_name_.find(name);
          // a fixed-|V| bus takes no support from a bank
          if (sg == nullptr || it == m_by_name_.end() || !(std::abs(mvar) > 0.0)
              || std::ranges::contains(r.reactive_fixed, name))
          {
            continue;
          }
          const auto d = ensure_dyn(it->second, *sg, mvar > 0.0 ? 1.0 : -1.0);
          if (!r.converged && r.reactive_ok) {
            auto& dc = m_dyn_[d];
            const auto c = static_cast<std::size_t>(dc.col.value_of());
            const double built = c < x.size() ? std::max(x[c], 0.0) : 0.0;
            dc.floors[blk] =
                std::min(built + std::abs(mvar), 100.0 * m_cfg_.reactive_step);
          }
        }
      }
      for (auto& dc : m_dyn_) {
        double need = 0.0;
        for (const auto& [b, v] : dc.floors) {
          need = std::max(need, v);
        }
        if (std::abs(need - dc.floor) > 1e-9) {
          dc.floor = need;
          m_system_.linear_interface().set_col_low(dc.col, need);
        }
      }
    }
    auto& li = m_system_.linear_interface();
    // Copy, not the live view: the rows added below make the backend
    // resize its solution arrays, which would leave a view dangling
    // (heap-use-after-free under ASan on the second bus).
    const auto sol = std::ranges::to<std::vector<double>>(li.get_col_sol());
    const auto& gens = m_system_.elements<GeneratorLP>();
    const auto& dems = m_system_.elements<DemandLP>();
    const auto& caps = m_system_.elements<CapacitorLP>();
    int added = 0;
    for (const auto& [key, val] : res.vrows) {
      const auto& [bus, su, tu, bu] = key;
      const auto& [v0, vmin, vmax, terms] = val;
      const auto* sc = find_scenario(su);
      const auto* sg = find_stage(tu);
      if (sc == nullptr || sg == nullptr) {
        continue;
      }
      std::map<int, std::pair<double, double>> at_bus;
      for (const auto& [j, dp, dq] : terms) {
        at_bus[j] = {dp, dq};
      }
      // a row below the band (or nearer its lower edge) raises |V|
      const bool low =
          v0 < vmin || !std::isfinite(vmax) || v0 - vmin < vmax - v0;
      if (m_cfg_.reactive_invest) {
        // candidate sites of this row: its buses by |∂|V|/∂Q|
        std::vector<std::pair<double, int>> by_dq;
        for (const auto& [j, dq] : at_bus) {
          if (std::abs(dq.second) > 1e-9) {
            by_dq.emplace_back(-std::abs(dq.second), j);
          }
        }
        std::ranges::sort(by_dq);
        std::vector<std::pair<int, double>> sites;
        sites.reserve(by_dq.size());
        for (const auto& [neg, j] : by_dq) {
          sites.emplace_back(j, at_bus.at(j).second);
        }
        st.vsites[key] = {std::move(sites), low};
      }
      std::map<ColIndex, double> coefs;
      double ax0 = 0.0;
      const auto add = [&](ColIndex col, double a)
      {
        coefs[col] += a;
        // a column made after the last solve (a new investment) is 0
        const auto c = static_cast<std::size_t>(col);
        ax0 += c < sol.size() ? a * sol[c] : 0.0;
      };
      for (const auto& g : gens) {
        const auto it = at_bus.find(ac_bus_of(g.generator().bus, sg->uid()));
        if (it == at_bus.end() || !g.is_active(*sg)) {
          continue;
        }
        // a PQ unit at a power factor injects Q = ratio·P too
        const auto& gen = g.generator();
        const double qr =
            std::isnan(gen.vset.value_or(nan_v)) && gen.power_factor
            ? reactive_ratio(*gen.power_factor)
            : 0.0;
        const auto& pc = g.lookup_generation_cols(*sc, *sg);
        if (const auto pit = pc.find(bu); pit != pc.end()) {
          add(pit->second, it->second.first + (qr * it->second.second));
        }
      }
      for (const auto& d : dems) {
        const auto it = at_bus.find(ac_bus_of(d.demand().bus, sg->uid()));
        if (it == at_bus.end() || !d.is_active(*sg)) {
          continue;
        }
        // the served load draws Q = qload / lmax (or its power factor)
        // per MW, as in the AC check's block data
        double qr = 0.0;
        const double lmax = d.block_lmax_at(*sc, *sg, bu).value_or(0.0);
        if (const auto ql = d.param_qload(sg->uid(), bu);
            ql && std::isfinite(*ql))
        {
          qr = lmax > 0.0 ? *ql / lmax : 0.0;
        } else if (const auto& pf = d.demand().power_factor) {
          qr = reactive_ratio(*pf);
        }
        const double a = -(it->second.first + (qr * it->second.second));
        const auto segs = d.load_segment_cols(*sc, *sg, bu);
        if (!segs.empty()) {
          for (const auto& c : segs) {
            add(c, a);
          }
        } else if (const auto& lc = d.lookup_load_cols(*sc, *sg);
                   lc.contains(bu))
        {
          add(lc.at(bu), a);
        }
      }
      for (const auto& c : caps) {
        const int cb = ac_bus_of(c.capacitor().bus, sg->uid());
        const auto it = at_bus.find(cb);
        const auto ccol = c.capacity_col_at(*sg);
        if (it == at_bus.end() || !ccol || !c.is_active(*sg)) {
          continue;
        }
        // a band-switched bank backs off above its band: its size only
        // raises |V| (rows below the band); a fixed bank works both ways
        const auto& cc = c.capacitor();
        const bool switched = m_cfg_.shunt_control
            && cc.switched.value_or(false)
            && (cc.vmin_pu.has_value() || cc.vmax_pu.has_value());
        if (switched && !low) {
          continue;
        }
        const double sign =
            c.capacitor().q_step.value_or(1.0) < 0.0 ? -1.0 : 1.0;
        add(*ccol, it->second.second * sign);
      }
      // the check's own banks: a capacitor raises |V| (rows below the
      // band), a reactor lowers it (rows above)
      for (const auto& dc : m_dyn_) {
        const auto it = at_bus.find(dc.bus);
        if (dc.stage != tu || it == at_bus.end() || (dc.sign > 0.0) != low) {
          continue;
        }
        add(dc.col, it->second.second * dc.sign);
      }
      SparseRow row;
      for (const auto& [col, a] : coefs) {
        if (std::abs(a) > 1e-12) {
          row.cmap[col] = a;
        }
      }
      if (row.cmap.empty()) {
        // no handle on the bus (held at its |V|): release its row
        if (const auto old = st.vrow.find(key); old != st.vrow.end()) {
          li.set_row_bounds(
              std::get<0>(old->second), -li.infinity(), li.infinity());
          st.vrow.erase(old);
        }
        continue;
      }
      // requested change a·(x − x0) ∈ [vmin − V0, vmax − V0]; a trust
      // region caps it at ±tr (a bus far below vmin asks for +tr now and
      // the rest at the next AC point)
      double dlo = vmin - v0;
      double dhi = std::isfinite(vmax) ? vmax - v0 : SparseRow::DblMax;
      if (const double tr = m_cfg_.voltage_trust_region; tr > 0.0) {
        dlo = std::clamp(dlo, -tr, tr);
        dhi = std::clamp(dhi, dlo, tr);
      }
      row.lowb = dlo + ax0;
      row.uppb = dhi < SparseRow::DblMax ? dhi + ax0 : SparseRow::DblMax;
      if (!std::isfinite(row.lowb)
          || std::ranges::any_of(row.cmap,
                                 [](const auto& kv)
                                 { return !std::isfinite(kv.second); }))
      {
        SPDLOG_WARN(
            "AC check: voltage row of bus '{}' skipped (non-finite "
            "sensitivity: V0 {}, lowb {})",
            m_buses_[bus]->bus().name,
            v0,
            row.lowb);
        continue;
      }
      if (m_cfg_.voltage_row_cost > 0.0) {
        // a priced deficit [p.u.]: raises the row towards vmin (below
        // the band) or lowers it towards vmax (above)
        double dur = 1.0;
        for (const auto& b : sg->blocks()) {
          if (b.uid() == bu) {
            dur = sg->real_duration(b);
          }
        }
        // one deficit column per (bus, block), reused by the rows of
        // later AC points (the released rows no longer bind it)
        auto sit = st.vslack.find(key);
        if (sit == st.vslack.end()) {
          sit = st.vslack
                    .emplace(key,
                             li.add_col(SparseCol {
                                 .cost = m_cfg_.voltage_row_cost * dur,
                                 .class_name = "Bus",
                                 .variable_name = "vdeficit",
                                 .variable_uid = m_buses_[bus]->uid(),
                                 .context = make_block_context(su, tu, bu),
                             }))
                    .first;
        }
        row.cmap[sit->second] = low ? 1.0 : -1.0;
        const bool two_sided = !low || row.uppb < SparseRow::DblMax;
        if (two_sided) {
          auto xit = st.vexcess.find(key);
          if (xit == st.vexcess.end()) {
            xit = st.vexcess
                      .emplace(key,
                               li.add_col(SparseCol {
                                   .cost = m_cfg_.voltage_row_cost * dur,
                                   .class_name = "Bus",
                                   .variable_name = "vexcess",
                                   .variable_uid = m_buses_[bus]->uid(),
                                   .context = make_block_context(su, tu, bu),
                               }))
                      .first;
          }
          row.cmap[xit->second] = low ? -1.0 : 1.0;
        }
      }
      if (const auto old = st.vrow.find(key); old != st.vrow.end()) {
        // the row of the previous AC point: released
        li.set_row_bounds(
            std::get<0>(old->second), -li.infinity(), li.infinity());
      }
      std::ignore = li.add_row(row);
      // Replay record: the slack columns above are auto-recorded, the row
      // must be too, or a reconstruct has the columns without the row.
      // Its final index: the record moves it ahead of any cut rows.
      const auto vrow = li.record_dynamic_row(row);
      st.vrow[key] = {vrow, row.lowb, row.uppb};
      ++added;
    }
    return added;
  }

  /// `reactive_invest`: the investment column of a reactive bank at
  /// `bus` in `stage` (sign > 0 a capacitor, < 0 a reactor), made on
  /// first use: capacity [MVAr] in [0, 100·reactive_step] at the annual
  /// `ac_check_reactive_candidate_cost` (2000 $/MVAr-year when 0) over
  /// the stage's hours.  Returns its index in `m_dyn_`.
  std::size_t ensure_dyn(int bus, const StageLP& stage, double sign)
  {
    // a bank persists: its column exists in `stage` and every later
    // stage, linked by C_t ≥ C_{t−1}; each stage pays the annuity of the
    // installed size (as Capacitor capacost), so a later stage adds only
    // the annuity of its increment
    const bool cap = sign > 0.0;
    std::optional<std::size_t> first;
    std::optional<ColIndex> prev;
    for (const auto& sg : m_system_.phase().stages()) {
      const auto k = std::tuple {bus, sg.uid(), cap};
      const bool from = sg.uid() == stage.uid() || first.has_value();
      auto it = m_dyn_at_.find(k);
      if (it == m_dyn_at_.end() && from) {
        it = m_dyn_at_.emplace(k, make_dyn(bus, sg, cap)).first;
      }
      if (it == m_dyn_at_.end()) {
        prev.reset();
        continue;
      }
      if (sg.uid() == stage.uid()) {
        first = it->second;
      }
      const auto col = m_dyn_[it->second].col;
      if (prev && m_dyn_link_.insert(k).second) {
        auto& li = m_system_.linear_interface();
        SparseRow row;
        row.cmap[col] = 1.0;
        row.cmap[*prev] = -1.0;
        row.lowb = 0.0;
        row.uppb = SparseRow::DblMax;
        std::ignore = li.add_row(row);
        li.record_dynamic_row(row);  // replayed with its columns
      }
      prev = col;
    }
    return first.value_or(0);
  }

  std::size_t make_dyn(int bus, const StageLP& stage, bool cap)
  {
    double hours = 0.0;
    for (const auto& b : stage.blocks()) {
      hours += stage.real_duration(b);
    }
    const double annual =
        m_cfg_.candidate_cost > 0.0 ? m_cfg_.candidate_cost : 2000.0;
    const auto* bus_lp = m_buses_[static_cast<std::size_t>(bus)];
    auto& li = m_system_.linear_interface();
    const auto col = li.add_col(SparseCol {
        .uppb = 100.0 * m_cfg_.reactive_step,
        .cost = annual * hours / 8760.0,
        .class_name = "Capacitor",
        .variable_name = cap ? "qinvest" : "rinvest",
        .variable_uid = bus_lp->uid(),
        .context = make_stage_context(
            m_system_.scene().scenarios().front().uid(), stage.uid()),
    });
    const auto d = m_dyn_.size();
    m_dyn_.push_back({
        .bus = bus,
        .stage = stage.uid(),
        .sign = cap ? 1.0 : -1.0,
        .col = col,
        .name = std::format("ac_{}_{}_t{}",
                            cap ? "qinv" : "rinv",
                            bus_lp->bus().name,
                            stage.uid()),
        .annual = annual,
    });
    SPDLOG_INFO("AC check: reactive investment candidate '{}' ({} $/MVAr-year)",
                m_dyn_.back().name,
                annual);
    return d;
  }

  /// `reactive_invest`: a live voltage row whose deficit is positive at
  /// the last LP solution has no reactive source with headroom: a
  /// candidate at its bus with the largest |∂|V|/∂Q| that has none yet
  /// (a Q-limited unit's bus counts: it is PQ in the sensitivities).
  /// Returns the number of new candidates.
  int invest_for_deficits(const DerateState& st)
  {
    auto& li = m_system_.linear_interface();
    if (!m_cfg_.reactive_invest || st.vslack.empty()) {
      return 0;
    }
    if (!li.supports_set_coeff()) {
      warn_once(
          "ac_check_reactive_invest: the solver cannot update coefficients; "
          "no reactive investment");
      return 0;
    }
    // The deficits are read before any candidate is added: add_col resizes
    // the backend's solution vector and leaves the get_col_sol() view
    // dangling (ASan heap-use-after-free, nightly 2026-12-18, "AC check:
    // voltage deficits invest in reactive support").
    std::vector<const Key*> deficits;
    {
      const auto sol = li.get_col_sol();
      for (const auto& [key, col] : st.vslack) {
        const auto c = static_cast<std::size_t>(col.value_of());
        if (c < sol.size() && sol[col] > 1e-6 && st.vrow.contains(key)) {
          deficits.push_back(&key);
        }
      }
    }
    const auto first = m_dyn_.size();
    int added = 0;
    for (const auto* key_ptr : deficits) {
      const auto& key = *key_ptr;
      const auto it = st.vsites.find(key);
      const auto* sg = find_stage(std::get<2>(key));
      if (it == st.vsites.end() || sg == nullptr) {
        continue;
      }
      const auto& [sites, low] = it->second;
      const double sign = low ? 1.0 : -1.0;
      for (const auto& [j, dq] : sites) {
        if (!m_dyn_at_.contains(std::tuple {j, sg->uid(), sign > 0.0})) {
          std::ignore = ensure_dyn(j, *sg, sign);
          ++added;
          break;
        }
      }
    }
    // the new banks enter the live rows of their stage (at x0 = 0, so the
    // row bounds stay)
    for (auto d = first; d < m_dyn_.size(); ++d) {
      const auto& dc = m_dyn_[d];
      for (const auto& [key, row] : st.vrow) {
        const auto sit = st.vsites.find(key);
        if (std::get<2>(key) != dc.stage || sit == st.vsites.end()
            || sit->second.second != (dc.sign > 0.0))
        {
          continue;
        }
        for (const auto& [j, dq] : sit->second.first) {
          if (j == dc.bus) {
            li.set_coeff(std::get<0>(row), dc.col, dq * dc.sign);
          }
        }
      }
    }
    return added;
  }

  /// The built size of the check's reactive investments [MVAr] (log +
  /// `ac_check_reactive_invest_s*_p*.csv`); returns the total.
  double report_invest(const std::filesystem::path& dir,
                       const std::string& tag) const
  {
    if (m_dyn_.empty()) {
      return 0.0;
    }
    const auto sol = m_system_.linear_interface().get_col_sol();
    double total = 0.0;
    CsvTable table {{
        {.name = "name", .kind = CsvKind::text},
        {.name = "bus", .kind = CsvKind::text},
        {.name = "stage", .kind = CsvKind::number},
        {.name = "kind", .kind = CsvKind::text},
        {.name = "mvar", .kind = CsvKind::number},
        {.name = "new_mvar", .kind = CsvKind::number},
        {.name = "annual_cost", .kind = CsvKind::number},
    }};
    std::map<std::pair<int, bool>, double> last;  // installed so far
    for (const auto& sg : m_system_.phase().stages()) {
      for (const auto& dc : m_dyn_) {
        if (dc.stage != sg.uid()) {
          continue;
        }
        const double mvar = std::max(sol[dc.col], 0.0);
        auto& before = last[{dc.bus, dc.sign > 0.0}];
        const double added = std::max(mvar - before, 0.0);
        before = mvar;
        total += added;
        table.add_row({
            std::format("{}", dc.name),
            std::format("{}",
                        m_buses_[static_cast<std::size_t>(dc.bus)]->bus().name),
            std::format("{}", dc.stage),
            dc.sign > 0.0 ? "capacitor" : "reactor",
            std::format("{:.3f}", mvar),
            std::format("{:.3f}", added),
            std::format("{:.1f}", mvar * dc.annual),
        });
        if (mvar > 1e-6) {
          SPDLOG_INFO(
              "AC check: reactive investment '{}': {:.1f} MVAr ({:.1f} "
              "new)",
              dc.name,
              mvar,
              added);
        }
      }
    }
    if (auto written = table.write(
            dir / std::format("ac_check_reactive_invest_{}.csv", tag));
        !written)
    {
      SPDLOG_WARN("AC check: {}", written.error());
    }
    return total;
  }

  /// A voltage row of `res` predicts a bus out of its band (by more than
  /// 1e-3 p.u.): the derate loop is not converged.
  [[nodiscard]] static bool voltage_out_of_band(const CheckResult& res)
  {
    return std::ranges::any_of(res.vrows,
                               [](const auto& kv)
                               {
                                 const auto& [v0, vmin, vmax, terms] =
                                     kv.second;
                                 return v0 < vmin - 1e-3 || v0 > vmax + 1e-3;
                               });
  }

  /// Largest voltage deficit [p.u.] of the live soft voltage rows at the
  /// last LP solution (0 with hard rows).
  [[nodiscard]] double voltage_deficit(const DerateState& st) const
  {
    if (st.vslack.empty()) {
      return 0.0;
    }
    const auto sol = m_system_.linear_interface().get_col_sol();
    double d = 0.0;
    for (const auto& [key, col] : st.vslack) {
      d = std::max(d, sol[col]);
    }
    return d;
  }

  /// Release every live voltage row of `st` (a rollback whose restored
  /// LP is not optimal).
  void release_all_voltage_rows(DerateState& st)
  {
    auto& li = m_system_.linear_interface();
    for (const auto& [key, val] : st.vrow) {
      li.set_row_bounds(std::get<0>(val), -li.infinity(), li.infinity());
    }
    st.vrow.clear();
  }

  /// Every bound and coefficient the derate changed back to its original
  /// value, the voltage rows released and the reactive floors dropped
  /// (the last resort of a rollback).
  void derate_reset(DerateState& st)
  {
    auto& li = m_system_.linear_interface();
    release_all_voltage_rows(st);
    for (const auto& [col, b] : st.col_base) {
      li.set_col_low(col, b.first);
      li.set_col_upp(col, b.second);
    }
    for (const auto& [row, b] : st.row_base) {
      li.set_row_bounds(row, b.first, b.second);
    }
    for (const auto& [rc, c] : st.coef_base) {
      li.set_coeff(rc.first, rc.second, c);
    }
    for (auto& dc : m_dyn_) {
      dc.floors.clear();
      if (dc.floor > 0.0) {
        dc.floor = 0.0;
        li.set_col_low(dc.col, 0.0);
      }
    }
    st.limit.clear();
    st.loss.clear();
    st.slope.clear();
    st.row_shift.clear();
  }

  /// Release the voltage rows of `st` that are not in `keep` (a roll
  /// back to the state `keep`).
  void release_voltage_rows(const DerateState& keep, DerateState& st)
  {
    auto& li = m_system_.linear_interface();
    for (const auto& [key, val] : st.vrow) {
      const auto it = keep.vrow.find(key);
      if (it != keep.vrow.end() && std::get<0>(it->second) == std::get<0>(val))
      {
        continue;
      }
      li.set_row_bounds(std::get<0>(val), -li.infinity(), li.infinity());
      if (it != keep.vrow.end()) {
        const auto& [row, lo, up] = it->second;
        li.set_row_bounds(row, lo, up);
      }
    }
  }

  int capacity_cuts(const CheckResult& res)
  {
    auto& li = m_system_.linear_interface();
    const auto& lines = m_system_.elements<LineLP>();
    int n = 0;
    for (const auto& [key, val] : res.lines) {
      const auto& [rating, q_ac, p_ac, dloss, recv, l_ac, f_dc, lf] = val;
      const auto& [li_idx, su, tu, bu] = key;
      const auto* sg = find_stage(tu);
      if (sg == nullptr) {
        continue;
      }
      const auto c = lines[li_idx].capacity_col_at(*sg);
      const double s_ac = std::hypot(p_ac, q_ac);
      if (!c || !(s_ac > (rating * (1.0 + 1e-6)) + 1e-6)) {
        continue;
      }
      const double low = li.get_col_low()[*c];
      const double upp = li.get_col_upp()[*c];
      const double nv = std::min(s_ac, upp);
      if (nv > low + 1e-6) {
        li.set_col_low(*c, nv);
        ++n;
      }
    }
    return n;
  }

  /// One calibration change (`ac_check_calibration_*.csv`).
  struct CalRecord
  {
    int pass {0};
    std::string zone {};
    std::string quantity {};
    ScenarioUid scenario {};
    StageUid stage {};
    BlockUid block {};
    std::string bus {};
    double before {0.0};
    double after {0.0};
    double deficit {0.0};
  };

  /// A zone taking part in the calibration.
  struct CalZone
  {
    const ReserveZoneLP* zone {nullptr};
    std::vector<int> buses {};  ///< bus indices (zone `buses`, else devices)
    int pilot {-1};
    /// provisions of the zone and the bus index of their device
    std::vector<std::pair<const ReserveProvisionLP*, int>> provs {};
    std::vector<int> ibr_buses {};
    bool weighted {false};
    /// slack Q excess [MVAr] at the last slack-mode raise, per block
    std::map<std::tuple<ScenarioUid, StageUid, BlockUid>, double> slack_prev {};
  };

  /// Calibrate once on the current solution (pass ≥ 1): the blocks the
  /// check solves (every block, or the `selected` subset), serially on
  /// one workspace.  Returns the number of requirement raises /
  /// coefficient changes applied to the LP (0: converged).
  int calibrate(int pass, std::vector<CalRecord>& records)
  {
    const auto& li = m_system_.linear_interface();
    const auto view = li.get_col_sol();
    std::vector<double> sol(view.size());
    for (std::size_t i = 0; i < sol.size(); ++i) {
      sol[i] = view[ColIndex {static_cast<int>(i)}];
    }
    if (m_cal_.empty()) {
      build_cal_zones();
    }
    if (m_cal_.empty()) {
      return 0;
    }
    const bool subset = m_cfg_.blocks == AcCheckBlocks::selected;
    AcWorkspace ws;
    ws.backend = m_backend_;
    ws.lu.profile = m_cfg_.lu_profile;
    ws.lu.pivot_mode = m_cfg_.lu_pivot_mode;
    ws.lu.growth_limit = m_cfg_.lu_growth_limit;
    ws.lu.threshold_fallback = m_cfg_.lu_threshold_fallback;
    ws.symbolics = &m_symbolics_;
    int changes = 0;
    for (const auto& scenario : m_system_.scene().scenarios()) {
      for (const auto& stage : m_system_.phase().stages()) {
        auto tpl = stage_template(stage);
        if (tpl.branches.empty()) {
          continue;
        }
        resolve_caps(tpl, stage, sol);
        for (const auto& block : stage.blocks()) {
          if (subset
              && !m_selected_.contains(
                  {scenario.uid(), stage.uid(), block.uid()}))
          {
            continue;
          }
          const auto bd = block_data(tpl, scenario, stage, block, sol, nullptr);
          BlockReport rep0;
          const auto base = solve_cal(tpl, bd, rep0, ws, nullptr);
          if (m_cfg_.calibrate_strength && pass == 1) {
            changes += calibrate_strength(
                tpl, scenario, stage, block.uid(), bd, pass, records);
          }
          if (m_cfg_.calibrate_voltage) {
            for (const bool raise : {true, false}) {
              changes += calibrate_voltage(
                  {
                      .tpl = &tpl,
                      .scenario = &scenario,
                      .stage = &stage,
                      .bu = block.uid(),
                      .bd = &bd,
                      .base = &base,
                      .rep0 = &rep0,
                      .sol = &sol,
                  },
                  raise,
                  pass,
                  records,
                  ws);
            }
          }
        }
      }
    }
    return changes;
  }

private:
  /// The block point a voltage calibration works on.
  struct CalBlock
  {
    const StageTemplate* tpl {nullptr};
    const ScenarioLP* scenario {nullptr};
    const StageLP* stage {nullptr};
    BlockUid bu {};
    const BlockData* bd {nullptr};
    const BlockSolution* base {nullptr};
    const BlockReport* rep0 {nullptr};
    const std::vector<double>* sol {nullptr};
  };

  /// A calibration solve: always from a flat start (the calibration as
  /// validated: an AC-infeasible block is sized from the best iterate
  /// of a flat start), never a warm or DC start, so the result does not
  /// depend on `ac_check_cold_start`, the block order or the threads.
  BlockSolution solve_cal(const StageTemplate& tpl,
                          const BlockData& bd,
                          BlockReport& rep,
                          AcWorkspace& ws,
                          const std::vector<Svc>* svc) const
  {
    static const std::vector<Svc> none {};
    return solve_block(tpl,
                       bd,
                       {},
                       rep,
                       ws,
                       acpf::ColdStart::flat,
                       svc != nullptr ? svc : &none);
  }

  void build_cal_zones()
  {
    const auto& zones = m_system_.elements<ReserveZoneLP>();
    const auto& provs = m_system_.elements<ReserveProvisionLP>();
    const auto& gens = m_system_.elements<GeneratorLP>();
    for (const auto& zone : zones) {
      if (!zone.auto_calibrate()) {
        continue;
      }
      CalZone cz {.zone = &zone};
      for (const auto& rp : provs) {
        const bool member = std::ranges::any_of(
            rp.reserve_zone_indexes_of(),
            [&](const auto& zi) { return &m_system_.element(zi) == &zone; });
        if (!member) {
          continue;
        }
        int bus = -1;
        if (rp.has_generator()) {
          bus = bus_of(m_system_.element(rp.generator_sid()).generator().bus);
        } else if (const auto& ci = rp.capacitor_index()) {
          bus = bus_of(m_system_.element(*ci).capacitor().bus);
        }
        cz.provs.emplace_back(&rp, bus);
      }
      const auto& rz = zone.reserve_zone();
      for (const auto& b : rz.buses) {
        if (const int i = bus_of(b); i >= 0) {
          cz.buses.push_back(i);
        }
      }
      if (cz.buses.empty()) {
        for (const auto& [rp, b] : cz.provs) {
          if (b >= 0 && !std::ranges::contains(cz.buses, b)) {
            cz.buses.push_back(b);
          }
        }
      }
      if (cz.buses.empty()) {  // a zone without devices: every bus
        for (int i = 0; std::cmp_less(i, m_buses_.size()); ++i) {
          cz.buses.push_back(i);
        }
      }
      if (rz.pilot_bus) {
        cz.pilot = bus_of(*rz.pilot_bus);
      }
      for (const auto& sid : rz.ibr_generators) {
        for (const auto& g : gens) {
          const auto& gg = g.generator();
          const bool match = std::holds_alternative<Uid>(sid)
              ? gg.uid == std::get<Uid>(sid)
              : gg.name == std::get<Name>(sid);
          if (match) {
            if (const int i = bus_of(gg.bus); i >= 0) {
              cz.ibr_buses.push_back(i);
            }
          }
        }
      }
      m_cal_.push_back(std::move(cz));
    }
  }

  /// Bus index of the reference (slack): the `reference_theta` bus,
  /// else the bus of the first PV unit, else 0.
  [[nodiscard]] int reference_bus(const StageTemplate& tpl) const
  {
    for (std::size_t i = 0; i < m_buses_.size(); ++i) {
      if (m_buses_[i]->bus().reference_theta.has_value()) {
        return tpl.ac_bus(static_cast<int>(i));
      }
    }
    for (const auto& u : tpl.units) {
      if (!std::isnan(u.vset)) {
        return u.bus;
      }
    }
    return 0;
  }

  [[nodiscard]] static bool pv_bus(const StageTemplate& tpl,
                                   const BlockData& bd,
                                   int bus)
  {
    for (std::size_t u = 0; u < tpl.units.size(); ++u) {
      if (tpl.units[u].bus == tpl.ac_bus(bus) && bd.unit_on[u] != 0
          && !std::isnan(tpl.units[u].vset) && bd.unit_qscale[u] > 0.0)
      {
        return true;
      }
    }
    return false;
  }

  /// Q–V effectiveness of the zone's provisions relative to `pilot`
  /// (B'' of the in-service branches, every bus but the reference PQ):
  /// w_k = (∂V_pilot/∂Q_k) / (∂V_pilot/∂Q_pilot) ∈ [0, 1], set on every
  /// row of the zone for the provisions without a user factor.
  int set_weights(const StageTemplate& tpl,
                  CalZone& cz,
                  const BlockData& bd,
                  int pilot)
  {
    cz.weighted = true;
    auto& li = m_system_.linear_interface();
    if (!li.supports_set_coeff()) {
      warn_once(
          "the solver cannot update coefficients: no Q-V effectiveness "
          "factors (calibration keeps w = 1)");
      return 0;
    }
    const auto n = m_buses_.size();
    const int ref = reference_bus(tpl);
    std::vector<double> b(n * n, 0.0);
    for (std::size_t k = 0; k < tpl.branches.size(); ++k) {
      if (bd.branch_on[k] == 0) {
        continue;
      }
      const auto& br = tpl.branches[k];
      const double z2 = (br.r * br.r) + (br.x * br.x);
      if (!(z2 > 0.0)) {
        continue;
      }
      const double y = br.x / z2;
      const auto i = static_cast<std::size_t>(br.from);
      const auto j = static_cast<std::size_t>(br.to);
      b[(i * n) + i] += y;
      b[(j * n) + j] += y;
      b[(i * n) + j] -= y;
      b[(j * n) + i] -= y;
    }
    const auto r = static_cast<std::size_t>(ref);
    for (std::size_t k = 0; k < n; ++k) {
      b[(r * n) + k] = 0.0;
      b[(k * n) + r] = 0.0;
      b[(k * n) + k] += 1e-9;
    }
    b[(r * n) + r] = 1.0;
    std::vector<double> rhs(n, 0.0);
    rhs[static_cast<std::size_t>(pilot)] = 1.0;
    if (!dense_solve(b, rhs, n)) {
      return 0;
    }
    const double sp = rhs[static_cast<std::size_t>(pilot)];
    if (!(sp > 0.0)) {
      return 0;
    }
    int n_set = 0;
    for (const auto& [rp, pbus] : cz.provs) {
      if (pbus < 0) {
        continue;
      }
      const int bus = tpl.ac_bus(pbus);  // a merged bus: its AC bus
      // the reference bus holds its |V|: its Q does not reach the pilot
      const double w = bus == ref
          ? 0.0
          : std::clamp(rhs[static_cast<std::size_t>(bus)] / sp, 0.0, 1.0);
      for (const auto q : {AcQuantity::reactive, AcQuantity::reactive_absorb}) {
        if (rp->ac_factor_given(q)) {
          continue;
        }
        for (const auto& sc : m_system_.scene().scenarios()) {
          for (const auto& sg : m_system_.phase().stages()) {
            for (const auto& blk : sg.blocks()) {
              const auto row = cz.zone->lookup_ac_row(q, sc, sg, blk.uid());
              const auto col = rp->lookup_ac_col(q, sc, sg, blk.uid());
              if (row && col) {
                li.set_coeff(*row, *col, w);
                ++n_set;
              }
            }
          }
        }
      }
    }
    return n_set > 0 ? 1 : 0;
  }

  /// Q injection [MVAr] at `bus` that brings the slack unit's Q back to
  /// its qmax (secant on the AC solution; 0 when it has no effect).
  double slack_relief(const StageTemplate& tpl,
                      const BlockData& bd,
                      int bus,
                      double over0,
                      double tol,
                      AcWorkspace& ws) const
  {
    const auto excess = [&](double qinj)
    {
      BlockData b2 = bd;
      b2.q_cons[static_cast<std::size_t>(bus)] -= qinj;
      BlockReport r;
      std::ignore = solve_cal(tpl, b2, r, ws, nullptr);
      return r.converged ? r.slack_q_over : nan_v;
    };
    double q0 = 0.0;
    double e0 = over0;
    double q1 = over0;
    double e1 = excess(q1);
    for (int it = 0; it < 12 && std::isfinite(e1) && std::abs(e1) > tol; ++it) {
      const double slope = (e1 - e0) / (q1 - q0);
      if (!(slope < -1e-9)) {
        break;  // the bus does not relieve the slack
      }
      const double q2 = std::max(q1 - (e1 / slope), 0.0);
      q0 = q1;
      e0 = e1;
      q1 = q2;
      e1 = excess(q1);
    }
    return std::isfinite(e1) && e1 <= tol ? q1 : 0.0;
  }

  int calibrate_voltage(const CalBlock& cb,
                        bool raise,
                        int pass,
                        std::vector<CalRecord>& records,
                        AcWorkspace& ws)
  {
    const auto& tpl = *cb.tpl;
    const auto& bd = *cb.bd;
    const auto& rep0 = *cb.rep0;
    const auto& scenario = *cb.scenario;
    const auto& stage = *cb.stage;
    const auto& sol = *cb.sol;
    const auto bu = cb.bu;
    auto& li = m_system_.linear_interface();
    const auto q = raise ? AcQuantity::reactive : AcQuantity::reactive_absorb;
    const auto vm = [&](int i)
    { return std::abs(cb.base->v[static_cast<std::size_t>(i)]); };
    const auto limit = [&](int i)
    {
      const auto& b = m_buses_[static_cast<std::size_t>(i)]->bus();
      return raise ? b.vmin_pu.value_or(rep0.converged ? nan_v : 0.9)
                   : b.vmax_pu.value_or(nan_v);
    };
    const int ref = reference_bus(tpl);
    static constexpr double cal_vtol = 1e-3;  ///< [p.u.]
    // the zone's worst PQ bus (the pilot when given) and whether it
    // breaches its limit
    struct Flag
    {
      CalZone* cz;
      int bus;
      double target;
    };
    std::vector<Flag> flags;
    std::vector<Flag> fallback;
    std::vector<Flag> cands;
    for (auto& cz : m_cal_) {
      if (!cz.zone->lookup_ac_row(q, scenario, stage, bu)) {
        continue;
      }
      int worst = -1;
      double worst_v = raise ? inf_v : -inf_v;
      const auto consider = [&](int pi)
      {
        const int i = tpl.ac_bus(pi);  // a merged bus: its AC bus
        if (i == ref || std::isnan(vm(i)) || pv_bus(tpl, bd, i)) {
          return;
        }
        if (raise ? vm(i) < worst_v : vm(i) > worst_v) {
          worst_v = vm(i);
          worst = i;
        }
      };
      if (cz.pilot >= 0) {
        consider(cz.pilot);
      }
      if (worst < 0) {
        for (const int i : cz.buses) {
          consider(i);
        }
      }
      if (worst < 0) {
        continue;
      }
      const double lim = limit(worst);
      if (std::isnan(lim)) {
        continue;
      }
      cands.push_back({.cz = &cz, .bus = worst, .target = lim});
      // a breach is more than cal_vtol below vmin (above vmax): the
      // fixed-weight increments approach the limit geometrically
      const bool breach = raise ? (!rep0.converged || worst_v < lim - cal_vtol)
                                : (rep0.converged && worst_v > lim + cal_vtol);
      if (breach && (rep0.converged || worst_v < lim - cal_vtol)) {
        flags.push_back({.cz = &cz, .bus = worst, .target = lim});
      } else if (breach) {
        fallback.push_back({.cz = &cz, .bus = worst, .target = lim});
      }
    }
    if (flags.empty()) {
      flags = std::move(fallback);  // AC-infeasible, no zone below vmin
    }
    // voltages in band but the slack unit beyond its qmax: the deficit is
    // the injection at the weakest zone bus that brings it back
    static constexpr double slack_qtol = 0.1;  ///< [MVAr]
    const bool slack_mode = m_cfg_.calibrate_slack_q && flags.empty() && raise
        && rep0.converged && rep0.slack_q_over > slack_qtol && !cands.empty();
    if (slack_mode) {
      const auto f = *std::ranges::min_element(
          cands, {}, [&](const Flag& c) { return vm(c.bus); });
      // raise again only while the excess falls (by >= 10 % per pass):
      // a zone whose sources do not relieve the slack stops here
      const auto key = std::tuple {scenario.uid(), stage.uid(), bu};
      auto& prev = f.cz->slack_prev;
      const auto it = prev.find(key);
      if (it == prev.end() || rep0.slack_q_over < 0.9 * it->second) {
        prev[key] = rep0.slack_q_over;
        flags.push_back(f);
      }
    }
    if (flags.empty()) {
      return 0;
    }
    // Q–V effectiveness factors at the first breach of each zone
    int changes = 0;
    if (raise && pass == 1) {
      for (const auto& f : flags) {
        if (!f.cz->weighted) {
          changes += set_weights(tpl, *f.cz, bd, f.bus);
        }
      }
    }
    std::vector<double> dq(flags.size(), 0.0);
    if (slack_mode) {
      dq[0] = slack_relief(
          tpl, bd, flags[0].bus, rep0.slack_q_over, slack_qtol, ws);
    } else {
      // one SVC per flagged zone at its worst bus
      std::vector<Svc> svc;
      svc.reserve(flags.size());
      for (const auto& f : flags) {
        svc.emplace_back(f.bus, f.target);
      }
      BlockReport r1;
      auto s1 = solve_cal(tpl, bd, r1, ws, &svc);
      if (r1.converged) {
        for (std::size_t k = 0; k < flags.size(); ++k) {
          const double qk = s1.svc_q[k];
          dq[k] = std::isnan(qk) ? 0.0 : std::max(raise ? qk : -qk, 0.0);
        }
      } else {
        // every breaching PQ bus of the flagged zones held at its limit
        std::vector<Svc> all;
        std::vector<std::size_t> owner;
        for (std::size_t k = 0; k < flags.size(); ++k) {
          for (const int pi : flags[k].cz->buses) {
            const int i = tpl.ac_bus(pi);  // a merged bus: its AC bus
            if (std::ranges::contains(all, i, &Svc::first)) {
              continue;
            }
            const double lim = limit(i);
            if (i == ref || pv_bus(tpl, bd, i) || std::isnan(lim)
                || (std::isfinite(vm(i))
                    && (raise ? vm(i) >= lim : vm(i) <= lim)))
            {
              continue;
            }
            all.emplace_back(i, lim);
            owner.push_back(k);
          }
        }
        BlockReport r2;
        auto s2 = solve_cal(tpl, bd, r2, ws, &all);
        if (r2.converged) {
          for (std::size_t j = 0; j < all.size(); ++j) {
            const double qk = s2.svc_q[j];
            if (!std::isnan(qk)) {
              dq[owner[j]] += std::max(raise ? qk : -qk, 0.0);
            }
          }
        } else {
          warn_once(std::format(
              "calibration: block s{} t{} b{} stays AC-infeasible with "
              "virtual SVCs; the requirement rises by the largest mismatch",
              scenario.uid(),
              stage.uid(),
              bu));
          for (auto& d : dq) {
            d = std::max(rep0.mismatch, m_cfg_.reactive_step);
          }
        }
      }
    }
    for (std::size_t k = 0; k < flags.size(); ++k) {
      if (!(dq[k] > 1e-6)) {
        continue;
      }
      const auto& cz = *flags[k].cz;
      const auto row = cz.zone->lookup_ac_row(q, scenario, stage, bu);
      if (!row) {
        continue;
      }
      double used = 0.0;
      for (const auto& [rp, b] : cz.provs) {
        if (const auto col = rp->lookup_ac_col(q, scenario, stage, bu)) {
          // a fixed capability (only its column bound) counts in full: its
          // LP value is arbitrary when the requirement is slack, so the
          // deficit must come on top of it (solver-independent); an
          // investment-linked column (bound by its capacity row) counts
          // at its LP value
          const auto ci = static_cast<std::size_t>(col->value_of());
          const double v =
              rp->ac_fixed_capability(q, scenario.uid(), stage.uid(), bu, sol)
                  .value_or(sol[ci]);
          used += li.get_coeff(*row, *col) * v;
        }
      }
      const double before =
          cz.zone->ac_requirement(q, scenario.uid(), stage.uid(), bu)
              .value_or(0.0);
      const double after =
          std::max(before, used + dq[k] + m_cfg_.calibrate_margin);
      if (after > before + 1e-6) {
        cz.zone->set_ac_requirement(
            li, q, scenario.uid(), stage.uid(), bu, after);
        ++changes;
        records.push_back({
            .pass = pass,
            .zone = cz.zone->reserve_zone().name,
            .quantity = raise ? "reactive" : "reactive_absorb",
            .scenario = scenario.uid(),
            .stage = stage.uid(),
            .block = bu,
            .bus = m_buses_[static_cast<std::size_t>(flags[k].bus)]->bus().name,
            .before = before,
            .after = after,
            .deficit = dq[k],
        });
      }
    }
    return changes;
  }

  /// Fault-level data of the zones from the Z-bus of the block: the
  /// contribution c = |Z_kj|·c0_g/|Z_kk| per MVA of each provision (c0 =
  /// 1/x''d, or the grid-forming factor) and S0 = the share of the
  /// online synchronous units that are not provisions (x''d 0.2 on
  /// their smax / pmax), k the zone's weakest bus.
  int calibrate_strength(const StageTemplate& tpl,
                         const ScenarioLP& scenario,
                         const StageLP& stage,
                         BlockUid bu,
                         const BlockData& bd,
                         int pass,
                         std::vector<CalRecord>& records)
  {
    auto& li = m_system_.linear_interface();
    const auto q = AcQuantity::fault_level;
    const auto n = m_buses_.size();
    const auto& gens = m_system_.elements<GeneratorLP>();
    int changes = 0;
    for (const auto& cz : m_cal_) {
      const auto row = cz.zone->lookup_ac_row(q, scenario, stage, bu);
      if (!row) {
        continue;
      }
      using C = acpf::Complex;
      std::vector<C> y(n * n, C {});
      for (std::size_t k = 0; k < tpl.branches.size(); ++k) {
        if (bd.branch_on[k] == 0) {
          continue;
        }
        const auto& br = tpl.branches[k];
        const C z {br.r, br.x};
        if (!(std::abs(z) > 0.0)) {
          continue;
        }
        const C ys = 1.0 / z;
        const auto i = static_cast<std::size_t>(br.from);
        const auto j = static_cast<std::size_t>(br.to);
        y[(i * n) + i] += ys;
        y[(j * n) + j] += ys;
        y[(i * n) + j] -= ys;
        y[(j * n) + i] -= ys;
      }
      // sources: the zone's fault-level provisions, the other online
      // synchronous (PV) units
      std::vector<std::pair<int, double>> prov_src;  // bus, admittance
      std::vector<std::pair<const ReserveProvisionLP*, int>> prov_cols;
      std::set<std::size_t> prov_gens;
      for (const auto& [rp, bus] : cz.provs) {
        if (bus < 0 || !rp->lookup_ac_col(q, scenario, stage, bu)) {
          continue;
        }
        const double s_g = rp->fault_level_rating(stage.uid(), bu);
        prov_src.emplace_back(bus, rp->fault_source_factor() * s_g);
        prov_cols.emplace_back(rp, bus);
        if (rp->has_generator()) {
          for (std::size_t g = 0; g < gens.size(); ++g) {
            if (&gens[g] == &m_system_.element(rp->generator_sid())) {
              prov_gens.insert(g);
            }
          }
        }
      }
      std::vector<std::pair<int, double>> other_src;
      for (std::size_t u = 0; u < tpl.units.size(); ++u) {
        const auto& us = tpl.units[u];
        if (bd.unit_on[u] == 0 || !(bd.unit_p[u] > 1e-6) || std::isnan(us.vset)
            || prov_gens.contains(us.gen))
        {
          continue;
        }
        double s_u = std::isfinite(bd.unit_pmax[u]) ? bd.unit_pmax[u] : 0.0;
        if (!std::isnan(us.smax)) {
          s_u = us.smax;
        }
        if (s_u > 0.0) {
          other_src.emplace_back(us.bus, s_u / 0.2);
        }
      }
      for (const auto& [bus, ya] : prov_src) {
        const auto i = static_cast<std::size_t>(bus);
        y[(i * n) + i] += C {0.0, -ya};
      }
      for (const auto& [bus, ya] : other_src) {
        const auto i = static_cast<std::size_t>(bus);
        y[(i * n) + i] += C {0.0, -ya};
      }
      for (std::size_t i = 0; i < n; ++i) {
        y[(i * n) + i] += C {1e-9, 0.0};
      }
      // candidate fault buses: pilot, else IBR buses, else zone buses
      std::vector<int> cand;
      if (cz.pilot >= 0) {
        cand.push_back(cz.pilot);
      } else if (!cz.ibr_buses.empty()) {
        cand = cz.ibr_buses;
      } else {
        cand = cz.buses;
      }
      int kbus = -1;
      std::vector<C> zk;
      double zkk = 0.0;
      for (const int k : cand) {
        auto a = y;
        std::vector<C> rhs(n, C {});
        rhs[static_cast<std::size_t>(k)] = 1.0;
        if (!dense_solve(a, rhs, n)) {
          continue;
        }
        const double zz = std::abs(rhs[static_cast<std::size_t>(k)]);
        if (zz > zkk) {
          zkk = zz;
          kbus = k;
          zk = std::move(rhs);
        }
      }
      if (kbus < 0 || !(zkk > 0.0)) {
        continue;
      }
      for (const auto& [rp, bus] : prov_cols) {
        if (rp->ac_factor_given(q) || !li.supports_set_coeff()) {
          continue;
        }
        const double c = std::abs(zk[static_cast<std::size_t>(bus)])
            * rp->fault_source_factor() / zkk;
        const auto col = rp->lookup_ac_col(q, scenario, stage, bu);
        li.set_coeff(*row, *col, c);
        ++changes;
      }
      double s0 = 0.0;
      for (const auto& [bus, ya] : other_src) {
        s0 += std::abs(zk[static_cast<std::size_t>(bus)]) * ya / zkk;
      }
      const auto [s0_old, user] =
          cz.zone->fault_level_base(scenario.uid(), stage.uid(), bu);
      std::ignore = s0_old;
      if (!user) {
        const double before =
            cz.zone->ac_requirement(q, scenario.uid(), stage.uid(), bu)
                .value_or(0.0);
        cz.zone->set_fault_level_base(li, scenario.uid(), stage.uid(), bu, s0);
        ++changes;
        records.push_back({
            .pass = pass,
            .zone = cz.zone->reserve_zone().name,
            .quantity = "fault_level",
            .scenario = scenario.uid(),
            .stage = stage.uid(),
            .block = bu,
            .bus = m_buses_[static_cast<std::size_t>(kbus)]->bus().name,
            .before = before,
            .after = cz.zone->ac_requirement(q, scenario.uid(), stage.uid(), bu)
                         .value_or(0.0),
            .deficit = 1.0 / zkk,  // fault level at the bus [MVA]
        });
      }
    }
    return changes;
  }

public:
  /// Log the slack bus of an island and why it was chosen, once per
  /// (bus, reason) (thread safe: the block pool).
  void log_slack(int bus, std::string_view why, std::size_t island) const
  {
    if (bus < 0) {
      return;
    }
    const std::scoped_lock lock(m_slack_log_mtx_);
    if (m_slack_logged_.emplace(bus, std::string {why}).second) {
      SPDLOG_INFO("AC check: island of {} bus(es): slack '{}' ({})",
                  island,
                  m_buses_[static_cast<std::size_t>(bus)]->bus().name,
                  why);
    }
  }

  void warn_once(const std::string& msg)
  {
    if (m_warned_.insert(msg).second) {
      SPDLOG_WARN("AC check: {}", msg);
    }
  }

private:
  [[nodiscard]] const ScenarioLP* find_scenario(ScenarioUid u) const
  {
    for (const auto& s : m_system_.scene().scenarios()) {
      if (s.uid() == u) {
        return &s;
      }
    }
    return nullptr;
  }
  [[nodiscard]] const StageLP* find_stage(StageUid u) const
  {
    for (const auto& s : m_system_.phase().stages()) {
      if (s.uid() == u) {
        return &s;
      }
    }
    return nullptr;
  }

  [[nodiscard]] int bus_of(const SingleId& id) const
  {
    return bus_index(id, m_by_uid_, m_by_name_);
  }

  /// The AC bus of a planning bus at @p stage: the bus it is merged into
  /// under `ac_check_tie_mode = merge` (itself otherwise).
  [[nodiscard]] int ac_bus_of(const SingleId& id, StageUid stage) const
  {
    const int i = bus_of(id);
    if (i < 0) {
      return i;
    }
    const std::scoped_lock lock(m_ac_bus_mtx_);
    const auto it = m_ac_bus_.find(stage);
    return (it == m_ac_bus_.end() || it->second.empty())
        ? i
        : it->second[static_cast<std::size_t>(i)];
  }

  /// Per-stage size of the expandable banks from the solution: `steps`
  /// of `q_step`, one step of the built size for a `whole` bank
  /// (calibration), the signed size of a continuous one, the built
  /// MVAr of a `reactive_invest` bank of the check.
  void resolve_caps(StageTemplate& tpl,
                    const StageLP& stage,
                    const std::vector<double>& sol) const
  {
    for (auto& c : tpl.caps) {
      if (c.dyn >= 0) {
        const auto col = static_cast<std::size_t>(
            m_dyn_[static_cast<std::size_t>(c.dyn)].col.value_of());
        c.qmax = col < sol.size() ? c.q_step * std::max(sol[col], 0.0) : 0.0;
        continue;
      }
      const auto& cap = m_system_.elements<CapacitorLP>()[c.cap];
      if (const auto col = cap.capacity_col_at(stage)) {
        const double size = sol[static_cast<std::size_t>(col->value_of())];
        const double sign = c.q_step < 0.0 ? -1.0 : 1.0;
        if (c.whole) {
          c.q_step = sign * std::max(size, 1e-9);
          c.nmax = size > 1e-9 ? 1 : 0;
        } else {
          c.nmax =
              static_cast<int>(std::floor((size / std::abs(c.q_step)) + 1e-9));
        }
        c.qmax = sign * std::abs(size);
      }
    }
  }

  [[nodiscard]] bool calibrating() const noexcept
  {
    return m_cfg_.calibrate_voltage || m_cfg_.calibrate_strength;
  }

  /// Branches, units and shunt banks of a stage.
  [[nodiscard]] StageTemplate stage_template(const StageLP& stage) const
  {
    StageTemplate tpl;
    // the one planning → AC conversion (p.u. on 1 MVA), shared with the
    // AC-OPF and gtopt-stability
    const auto net =
        acpf::network_from_system(m_system_,
                                  stage,
                                  {
                                      .s_base_mva = 1.0,
                                      .pu_base_mva = m_cfg_.base_mva,
                                      .zero_impedance = m_cfg_.tie_mode,
                                  });
    tpl.b_shunt = net.b_shunt;
    tpl.bus_map = net.bus_map;
    tpl.ties = net.merged;
    {
      const std::scoped_lock lock(m_ac_bus_mtx_);
      m_ac_bus_[stage.uid()] = tpl.bus_map;
    }
    if (!tpl.bus_map.empty()) {
      tpl.ref_bus.assign(tpl.bus_map.size(), -1);
      for (std::size_t i = 0; i < tpl.bus_map.size(); ++i) {
        auto& rb = tpl.ref_bus[static_cast<std::size_t>(tpl.bus_map[i])];
        if (rb < 0 && m_buses_[i]->bus().reference_theta.has_value()) {
          rb = static_cast<int>(i);
        }
      }
    }
    if (sparse_lu::dump_enabled()) {
      const auto nsys = m_buses_.size();
      std::size_t nac = nsys;
      if (!tpl.bus_map.empty()) {
        nac = 0;
        for (const int a : tpl.bus_map) {
          nac = std::max(nac, static_cast<std::size_t>(a) + 1);
        }
      }
      tpl.bus_kv.assign(nac, 0.0);
      for (std::size_t i = 0; i < nsys; ++i) {
        const auto a =
            tpl.bus_map.empty() ? i : static_cast<std::size_t>(tpl.bus_map[i]);
        if (a < nac && tpl.bus_kv[a] == 0.0) {
          tpl.bus_kv[a] = m_buses_[i]->bus().voltage.value_or(0.0);
        }
      }
    }
    tpl.branches.reserve(net.branches.size());
    for (const auto& lb : net.branches) {
      tpl.branches.push_back({
          .line = lb.line,
          .from = lb.br.from,
          .to = lb.br.to,
          .r = lb.br.r,
          .x = lb.br.x,
          .tap = lb.br.tap,
          .shift = lb.br.shift,
          .b = lb.br.b,
          .vkv = lb.vkv,
          .orig_from = lb.orig_from,
          .orig_to = lb.orig_to,
      });
    }
    const auto& gens = m_system_.elements<GeneratorLP>();
    // VRE: a solar / wind type, or a unit with a GeneratorProfile
    std::set<std::size_t> profiled;
    for (const auto& prof : m_system_.elements<GeneratorProfileLP>()) {
      const auto& id = prof.generator_profile().generator;
      for (std::size_t g = 0; g < gens.size(); ++g) {
        const auto* u = std::get_if<Uid>(&id);
        if ((u != nullptr && gens[g].uid() == *u)
            || (u == nullptr && gens[g].generator().name == std::get<Name>(id)))
        {
          profiled.insert(g);
        }
      }
    }
    for (std::size_t g = 0; g < gens.size(); ++g) {
      const auto& gen = gens[g].generator();
      const int bi = bus_of(gen.bus);
      if (bi < 0) {
        continue;
      }
      const auto type = lower(gen.type.value_or(""));
      const bool solar =
          type.contains("solar") || type == "pv" || type.contains("photovolt");
      const bool vre = solar || type.contains("wind") || type.contains("eolic")
          || (type.empty() && profiled.contains(g));
      tpl.units.push_back({
          .gen = g,
          .bus = tpl.ac_bus(bi),
          .orig_bus = bi,
          // `ac_check_voltage_control = false`: every unit PQ
          .vset = m_cfg_.voltage_control ? gen.vset.value_or(nan_v) : nan_v,
          .qmin = gen.qmin.value_or(nan_v),
          .qmax = gen.qmax.value_or(nan_v),
          .smax = gen.smax.value_or(nan_v),
          .ratio = gen.power_factor ? reactive_ratio(*gen.power_factor) : 0.0,
          .vmin = gen.vmin_pu.value_or(nan_v),
          .vmax = gen.vmax_pu.value_or(nan_v),
          .vre = vre,
          .solar = solar,
      });
    }
    const auto& caps = m_system_.elements<CapacitorLP>();
    for (std::size_t c = 0; c < caps.size(); ++c) {
      const auto& cap = caps[c];
      if (!cap.is_active(stage)) {
        continue;
      }
      const int bi = bus_of(cap.capacitor().bus);
      if (bi < 0) {
        continue;
      }
      const auto& cc = cap.capacitor();
      const bool expandable = cap.capacity_col_at(stage).has_value();
      const double size = expandable
          ? 0.0  // resolved per stage from the solution (resolve_caps)
          : cap.capacity_at(stage, 0.0);
      const bool band = cc.vmin_pu.has_value() || cc.vmax_pu.has_value();
      const bool controlled =
          m_cfg_.shunt_control && cc.switched.value_or(false) && band;
      const bool continuous = controlled
          && m_cfg_.shunt_dispatch == AcShuntDispatch::automatic
          && !cc.integer_steps.value_or(true);
      // calibrating: an expandable stepped bank without q_step is one
      // step of its built size (a zero step would drop it from the check)
      const bool whole =
          calibrating() && expandable && !continuous && !cc.q_step.has_value();
      // a continuous bank needs no step: its sign only
      const double step = cc.q_step.value_or(
          (whole || (continuous && expandable)) ? 1.0 : size);
      if (!(std::abs(step) > 0.0) || !std::isfinite(step)) {
        continue;
      }
      const double sign = step < 0.0 ? -1.0 : 1.0;
      tpl.caps.push_back({
          .cap = c,
          .whole = whole,
          .bus = tpl.ac_bus(bi),
          .q_step = step,
          .nmax = static_cast<int>(std::floor((size / std::abs(step)) + 1e-9)),
          .controlled = controlled,
          .continuous = continuous,
          .qmax = sign * std::abs(size),
          .vmin = cc.vmin_pu.value_or(nan_v),
          .vmax = cc.vmax_pu.value_or(nan_v),
      });
    }
    // `reactive_invest`: the check's own banks of the stage, continuous
    // within the bus band (0.95 - 1.05 when unset)
    for (std::size_t d = 0; d < m_dyn_.size(); ++d) {
      const auto& dc = m_dyn_[d];
      if (dc.stage != stage.uid()) {
        continue;
      }
      const auto& b = m_buses_[static_cast<std::size_t>(dc.bus)]->bus();
      tpl.caps.push_back({
          .bus = tpl.ac_bus(dc.bus),
          .q_step = dc.sign,
          .controlled = true,
          .continuous = true,
          .vmin = b.vmin_pu.value_or(0.95),
          .vmax = b.vmax_pu.value_or(1.05),
          .dyn = static_cast<int>(d),
      });
    }
    return tpl;
  }

  /// The block's injections, branch status and units from the solution.
  BlockData block_data(const StageTemplate& tpl,
                       const ScenarioLP& scenario,
                       const StageLP& stage,
                       const BlockLP& block,
                       const std::vector<double>& sol,
                       const DerateState* st)
  {
    const auto& li = m_system_.linear_interface();
    const auto bu = block.uid();
    const auto nb = m_buses_.size();
    const auto at = [&](ColIndex c)
    { return sol[static_cast<std::size_t>(c.value_of())]; };
    BlockData bd;
    bd.bu = bu;
    bd.su = scenario.uid();
    bd.tu = stage.uid();
    bd.duration = block.duration();
    bd.p_inj.assign(nb, 0.0);
    bd.q_cons.assign(nb, 0.0);
    const bool merged = !tpl.ties.empty();
    if (merged) {
      bd.p_sched.assign(nb, 0.0);
    }
    const auto& lines = m_system_.elements<LineLP>();
    const auto nbr = tpl.branches.size();
    bd.branch_on.assign(nbr, 0);
    bd.loss_dc.assign(nbr, 0.0);
    bd.flow_dc.assign(nbr, 0.0);
    bd.shift.assign(nbr, 0.0);
    bd.rating.assign(nbr, 0.0);
    bd.rating_fallback.assign(nbr, 0);
    // `ac_check_lindistflow = system`: the LP's squared voltage w of
    // every LinDistFlow bus (-1: a DC-zone bus)
    std::vector<double> w;
    if (m_system_ldf_) {
      w.assign(nb, -1.0);
      bd.tap.assign(nbr, nan_v);
      bool any = false;
      for (std::size_t i = 0; i < nb; ++i) {
        const auto& wc = m_buses_[i]->vsq_cols_at(scenario, stage);
        if (const auto it = wc.find(bu); it != wc.end()) {
          w[i] = at(it->second);
          any = true;
        }
      }
      if (any) {
        bd.vm_ldf.assign(nb, nan_v);
        for (std::size_t i = 0; i < nb; ++i) {
          if (w[i] > 0.0) {
            bd.vm_ldf[static_cast<std::size_t>(
                tpl.ac_bus(static_cast<int>(i)))] = std::sqrt(w[i]);
          }
        }
      }
    }
    // A LinDistFlow line's active / reactive balance terms at its ends
    // (the identity of `ldf_ac_check`): the flow and reactive-loss
    // secant columns, less the `ldf_*loss_*` constants booked as line
    // losses, plus the LP's line-charging injection (b/2)·w, which the
    // AC branch model injects itself.  Adds Q to the consumed Q of the
    // ends; returns (pa, pb, solved tap or NaN).
    const auto ldf_terms = [&](const LineLP::LdfAcRec& rec, int ia, int ib)
    {
      double pa = -rec.booked_pa;
      double pb = -rec.booked_pb;
      double qa = -rec.booked_qa;
      double qb = -rec.booked_qb;
      for (const auto* terms : {&rec.pterms, &rec.lossterms}) {
        for (const auto& [col, ca, cb] : *terms) {
          pa += ca * at(col);
          pb += cb * at(col);
        }
      }
      for (const auto& [col, ca, cb] : rec.qterms) {
        qa += ca * at(col);
        qb += cb * at(col);
      }
      const double wa = ia >= 0 ? w[static_cast<std::size_t>(ia)] : -1.0;
      const double wb = ib >= 0 ? w[static_cast<std::size_t>(ib)] : -1.0;
      double tap = nan_v;
      if (rec.ycol) {
        if (const double y = at(*rec.ycol); y > 0.0 && wa > 0.0) {
          tap = std::sqrt(wa / y);
        }
      }
      if (rec.charging != 0.0) {
        const double t = std::isnan(tap) ? rec.tap : tap;
        const double wa_t =
            rec.ycol ? at(*rec.ycol) : std::max(wa, 0.0) / (t * t);
        qa += 0.5 * rec.charging * wa_t;
        qb += 0.5 * rec.charging * std::max(wb, 0.0);
      }
      if (ia >= 0) {
        bd.q_cons[static_cast<std::size_t>(tpl.ac_bus(ia))] += qa;
      }
      if (ib >= 0) {
        bd.q_cons[static_cast<std::size_t>(tpl.ac_bus(ib))] += qb;
      }
      return std::tuple {pa, pb, tap};
    };
    const auto rec_bus = [&](Uid uid)
    {
      const auto it = m_by_uid_.find(uid);
      return it == m_by_uid_.end() ? -1 : it->second;
    };
    for (std::size_t k = 0; k < nbr; ++k) {
      const auto& br = tpl.branches[k];
      const auto& line = lines[br.line];
      bd.shift[k] = br.shift;
      // Controllable PST: the AC check sees the solved angle α [deg].
      bool alpha_missing = false;
      if (line.is_controllable_pst()) {
        const auto& acols = line.phase_shift_cols_at(scenario, stage);
        if (const auto it = acols.find(bu); it != acols.end()) {
          bd.shift[k] = at(it->second) * std::numbers::pi / 180.0;
        } else {
          alpha_missing = true;
        }
      }
      double pa = 0.0;
      double pb = 0.0;
      double built = inf_v;
      const auto* rec =
          m_system_ldf_ ? line.ldf_ac_rec(scenario, stage, bu) : nullptr;
      if (rec != nullptr) {
        // a LinDistFlow line: in service when its status (switch,
        // candidate, replacement) is
        if (line.ldf_ac_status(scenario, stage, bu, sol) < 1e-6) {
          continue;
        }
        const auto [ta, tb, tap] =
            ldf_terms(*rec, rec_bus(rec->bus_a), rec_bus(rec->bus_b));
        pa = ta;
        pb = tb;
        bd.tap[k] = tap;
        if (const auto c = line.capacity_col_at(stage)) {
          built = at(*c);
        }
      } else {
        const auto* terms = line.ac_terms(scenario, stage, bu);
        if (terms == nullptr || terms->empty()) {
          continue;  // out of service in the block
        }
        // built: an expandable line counts from its installed capacity
        if (const auto c = line.capacity_col_at(stage)) {
          built = at(*c);
        } else {
          built = line.capacity_at(stage);
        }
        if (!(built > 1e-6)) {
          continue;
        }
        for (const auto& [col, ca, cb] : *terms) {
          pa += ca * at(col);
          pb += cb * at(col);
        }
      }
      if (alpha_missing) {
        // In service without an α column: the AC check (and the export)
        // would use the template's angle; never silently.
        SPDLOG_WARN(
            "AC check: controllable PST line '{}' is in service in block {} "
            "(scenario {}, stage {}) but has no angle column; using the "
            "template shift {} deg",
            line.line().name,
            bu,
            scenario.uid(),
            stage.uid(),
            br.shift * 180.0 / std::numbers::pi);
      }
      // the line's terms are network flow, not bus injection
      bd.p_inj[static_cast<std::size_t>(br.from)] -= pa;
      bd.p_inj[static_cast<std::size_t>(br.to)] -= pb;
      if (merged) {
        bd.p_sched[static_cast<std::size_t>(br.orig_from)] -= pa;
        bd.p_sched[static_cast<std::size_t>(br.orig_to)] -= pb;
      }
      bd.loss_dc[k] = -(pa + pb);
      bd.flow_dc[k] = 0.5 * (pb - pa);
      bd.branch_on[k] = 1;
      if (const double smax = line.line().smax.value_or(0.0); smax > 0.0) {
        bd.rating[k] = smax;
      } else {
        double r = std::max(line.param_tmax_ab(stage.uid(), bu).value_or(0.0),
                            line.param_tmax_ba(stage.uid(), bu).value_or(0.0));
        if (std::isfinite(built) && line.capacity_col_at(stage)) {
          r = built;
        }
        if (r > 0.0 && r < LinearProblem::DblMax / 2 && r < li.infinity() / 2) {
          bd.rating[k] = r;
          bd.rating_fallback[k] = 1;
        }
      }
      if (bd.rating[k] > 0.0) {
        bd.flow_load += std::abs(bd.flow_dc[k]) / bd.rating[k];
      }
    }
    // merged LP ties: their LP flow, and their terms at the planning
    // buses (inside a merged bus they cancel: a tie is lossless)
    if (merged) {
      const auto nt = tpl.ties.size();
      bd.tie_flow_dc.assign(nt, 0.0);
      bd.tie_on.assign(nt, 0);
      const bool split_ties =
          m_system_.options().tie_cycle_mode() == TieCycleMode::split;
      if (split_ties) {
        bd.tie_w.assign(nt, std::numeric_limits<double>::infinity());
      } else {
        bd.tie_w.clear();
      }
      for (std::size_t t = 0; t < nt; ++t) {
        const auto& tie = tpl.ties[t];
        if (split_ties) {
          // the tie's flow limit, as its LP split row weighs it
          const auto& tl = lines[tie.line];
          const double r =
              std::max(tl.param_tmax_ab(stage.uid(), bu).value_or(0.0),
                       tl.param_tmax_ba(stage.uid(), bu).value_or(0.0));
          if (r > 0.0 && r < LinearProblem::DblMax / 2) {
            bd.tie_w[t] = r;
          }
        }
        double pa = 0.0;
        double pb = 0.0;
        if (const auto* rec = m_system_ldf_
                ? lines[tie.line].ldf_ac_rec(scenario, stage, bu)
                : nullptr)
        {
          if (lines[tie.line].ldf_ac_status(scenario, stage, bu, sol) < 1e-6) {
            continue;
          }
          const auto [ta, tb, tap] =
              ldf_terms(*rec, rec_bus(rec->bus_a), rec_bus(rec->bus_b));
          std::ignore = tap;
          pa = ta;
          pb = tb;
        } else {
          const auto* terms = lines[tie.line].ac_terms(scenario, stage, bu);
          if (terms == nullptr || terms->empty()) {
            continue;
          }
          for (const auto& [col, ca, cb] : *terms) {
            pa += ca * at(col);
            pb += cb * at(col);
          }
        }
        bd.p_sched[static_cast<std::size_t>(tie.orig_from)] -= pa;
        bd.p_sched[static_cast<std::size_t>(tie.orig_to)] -= pb;
        // a lossy tie (tie_line_losses): its loss stays on the merged bus
        const auto root = static_cast<std::size_t>(tpl.ac_bus(tie.orig_from));
        bd.p_inj[root] -= pa + pb;
        bd.tie_flow_dc[t] = 0.5 * (pb - pa);
        bd.tie_on[t] = 1;
      }
    }
    // booked AC − DC losses (derate) are network, not bus loads
    if (st != nullptr) {
      for (std::size_t i = 0; i < nb; ++i) {
        const auto& rows = m_buses_[i]->balance_rows_at(scenario, stage);
        if (const auto rit = rows.find(bu); rit != rows.end()) {
          if (const auto sit = st->row_shift.find(rit->second);
              sit != st->row_shift.end())
          {
            bd.p_inj[static_cast<std::size_t>(
                tpl.ac_bus(static_cast<int>(i)))] += sit->second;
            if (merged) {
              bd.p_sched[i] += sit->second;
            }
          }
        }
      }
    }
    // LinDistFlow buses: the LP's shunt injection shunt·w and capacitor
    // injection are in the line identity but not loads (the AC network
    // injects them itself)
    if (!w.empty()) {
      for (std::size_t i = 0; i < nb; ++i) {
        if (w[i] < 0.0) {
          continue;
        }
        bd.q_cons[static_cast<std::size_t>(tpl.ac_bus(static_cast<int>(i)))] +=
            m_buses_[i]->bus().shunt_q.value_or(0.0) * w[i];
      }
      const auto& caps = m_system_.elements<CapacitorLP>();
      for (const auto& cap : caps) {
        const int b = bus_of(cap.capacitor().bus);
        if (b < 0 || w[static_cast<std::size_t>(b)] < 0.0) {
          continue;
        }
        const auto& n = cap.steps_cols_at(scenario, stage);
        const auto nit = n.find(bu);
        const auto& q = m_buses_[static_cast<std::size_t>(b)]->qbalance_rows_at(
            scenario, stage);
        const auto qit = q.find(bu);
        if (nit == n.end() || qit == q.end()) {
          continue;
        }
        bd.q_cons[static_cast<std::size_t>(tpl.ac_bus(b))] +=
            li.get_coeff(qit->second, nit->second) * at(nit->second);
      }
    }
    // a LinDistFlow bus: its reactive load and units are in the line
    // identity (the LP's own Q balance)
    const auto ldf_bus = [&](int bi)
    { return !w.empty() && bi >= 0 && w[static_cast<std::size_t>(bi)] >= 0.0; };
    // demands: reactive load of the served share
    const auto& dems = m_system_.elements<DemandLP>();
    for (std::size_t di = 0; di < dems.size(); ++di) {
      const auto& dem = dems[di];
      if (!dem.is_active(stage)) {
        continue;
      }
      const int bi = bus_of(dem.demand().bus);
      if (bi < 0) {
        continue;
      }
      double served = dem.load_col_offset(scenario, stage, bu);
      const auto segs = dem.load_segment_cols(scenario, stage, bu);
      if (!segs.empty()) {
        for (const auto& c : segs) {
          served += at(c);
        }
      } else {
        const auto& lc = dem.lookup_load_cols(scenario, stage);
        if (const auto it = lc.find(bu); it != lc.end()) {
          served += at(it->second);
        }
      }
      bd.demand += served;
      const double lmax = dem.block_lmax_at(scenario, stage, bu).value_or(0.0);
      const auto qload = dem.param_qload(stage.uid(), bu);
      double q = 0.0;
      if (qload && std::isfinite(*qload)) {
        q = lmax > 0.0 ? *qload * served / lmax : *qload;
      } else if (const auto& pf = dem.demand().power_factor) {
        q = reactive_ratio(*pf) * served;
      }
      if (!ldf_bus(bi)) {  // else its Q is in the LinDistFlow identity
        bd.q_cons[static_cast<std::size_t>(tpl.ac_bus(bi))] += q;
      }
      if (m_cfg_.emit_operating_points) {
        bd.dem_idx.push_back(di);
        bd.dem_p.push_back(served);
        bd.dem_q.push_back(q);
      }
    }
    // units
    const auto& gens = m_system_.elements<GeneratorLP>();
    const auto nu = tpl.units.size();
    bd.unit_on.assign(nu, 0);
    bd.unit_p.assign(nu, 0.0);
    bd.unit_pmin.assign(nu, 0.0);
    bd.unit_pmax.assign(nu, 0.0);
    bd.unit_qscale.assign(nu, 1.0);
    bd.unit_built.assign(nu, nan_v);
    for (std::size_t u = 0; u < nu; ++u) {
      const auto& us = tpl.units[u];
      const auto& pc = gens[us.gen].lookup_generation_cols(scenario, stage);
      const auto pit = pc.find(bu);
      if (pit == pc.end()) {
        continue;
      }
      bd.unit_on[u] = 1;
      bd.unit_p[u] = at(pit->second);
      // an open bound is ±inf here, not the solver's infinity (1e20, 1e30)
      bd.unit_pmin[u] = li.is_neg_inf(li.get_col_low_raw()[pit->second])
          ? -std::numeric_limits<double>::infinity()
          : li.get_col_low()[pit->second];
      bd.unit_pmax[u] = li.is_pos_inf(li.get_col_upp_raw()[pit->second])
          ? std::numeric_limits<double>::infinity()
          : li.get_col_upp()[pit->second];
      bd.vre += us.vre ? bd.unit_p[u] : 0.0;
      bd.solar += us.solar ? bd.unit_p[u] : 0.0;
      if (const auto kcol = gens[us.gen].capacity_col_at(stage);
          kcol && calibrating())
      {
        // an expandable unit holds voltage only with what is built
        const double built = std::max(at(*kcol), 0.0);
        const double bound = li.get_col_upp()[*kcol];
        bd.unit_built[u] = built;
        // built <= 1e-6: nothing built, the unit gives no Q
        bd.unit_qscale[u] = 0.0;
        if (built > 1e-6) {
          bd.unit_qscale[u] = (std::isfinite(bound) && bound > 0.0)
              ? std::min(built / bound, 1.0)
              : 1.0;
        }
      }
      // `ac_check_pv_dispatched`: an offline unit holds no voltage (PQ,
      // Q = 0)
      const bool offline_pv = m_cfg_.pv_dispatched && !std::isnan(us.vset)
          && !(bd.unit_p[u] > 1e-6);
      if (offline_pv) {
        bd.unit_qscale[u] = 0.0;
      }
      if (ldf_bus(us.orig_bus)) {
        // a LinDistFlow bus: a PQ unit's LP Q is in the line identity; a
        // PV unit's LP Q is given back (its AC Q is solved; an offline
        // one of `ac_check_pv_dispatched` is at Q = 0)
        if (!std::isnan(us.vset)) {
          const auto& qrows =
              m_buses_[static_cast<std::size_t>(us.orig_bus)]->qbalance_rows_at(
                  scenario, stage);
          if (const auto qit = qrows.find(bu); qit != qrows.end()) {
            double q_lp = li.get_coeff(qit->second, pit->second) * bd.unit_p[u];
            const auto& qc = gens[us.gen].qgen_cols_at(scenario, stage);
            if (const auto qq = qc.find(bu); qq != qc.end()) {
              q_lp += li.get_coeff(qit->second, qq->second) * at(qq->second);
            }
            bd.q_cons[static_cast<std::size_t>(us.bus)] += q_lp;
          }
        }
        continue;
      }
      if (std::isnan(us.vset) || offline_pv) {
        // a PQ unit: Q at its power factor, else 0 within [qmin, qmax]
        double q = us.ratio * bd.unit_p[u];
        if (us.ratio == 0.0) {
          q = std::clamp(0.0,
                         std::isnan(us.qmin) ? -inf_v : us.qmin,
                         std::isnan(us.qmax) ? inf_v : us.qmax);
        }
        bd.q_cons[static_cast<std::size_t>(us.bus)] -= q;
      }
    }
    return bd;
  }

  /// The island's part of the block operating point
  /// (`ac_check_emit_operating_points`): unit P (scheduled + slack
  /// share, set by the caller) and Q, bus shunts, the slack, bank steps.
  /// The reactive generation of a PV / slack bus is split among its
  /// voltage-holding units by `acpf::split_bus_q` (the one split of
  /// gtopt and gtopt-stability): the same fraction of their Q ranges at
  /// their P, unclamped (the parts sum to the bus Q), equal parts when a
  /// range is unbounded.  A PQ unit keeps its scheduled Q.
  static void fill_operating_point(const StageTemplate& tpl,
                                   const BlockData& bd,
                                   const std::vector<int>& members,
                                   const std::vector<int>& local,
                                   const std::vector<std::size_t>& isl_units,
                                   const std::vector<std::size_t>& isl_caps,
                                   const std::vector<int>& steps,
                                   const acpf::Network& net,
                                   const acpf::Result& r,
                                   int slack,
                                   BlockSolution& out)
  {
    const auto n = members.size();
    for (std::size_t q = 0; q < n; ++q) {
      const auto i = static_cast<std::size_t>(members[q]);
      out.bus_b[i] = net.b_shunt[q];
      out.bus_slack[i] = std::cmp_equal(q, slack) ? 1 : 0;
    }
    for (const auto c : isl_caps) {
      out.cap_steps[c] = steps[c];
    }
    // the voltage-holding units of each island bus and their Q ranges
    std::vector<std::vector<std::size_t>> holders(n);
    std::vector<std::vector<std::pair<double, double>>> ranges(n);
    const auto holds = [&](std::size_t u)
    { return !std::isnan(tpl.units[u].vset) && bd.unit_qscale[u] > 0.0; };
    for (const auto u : isl_units) {
      if (std::isnan(out.unit_p[u])) {
        out.unit_p[u] = bd.unit_p[u];
      }
      if (!holds(u)) {
        continue;
      }
      const auto q = static_cast<std::size_t>(
          local[static_cast<std::size_t>(tpl.units[u].bus)]);
      holders[q].push_back(u);
      ranges[q].push_back(q_range(tpl.units[u], bd.unit_p[u]));
    }
    for (std::size_t q = 0; q < n; ++q) {
      if (holders[q].empty()) {
        continue;
      }
      const double qg = r.s_bus[q].imag() + net.s_load[q].imag();
      const auto split = acpf::split_bus_q(qg, ranges[q]);
      for (std::size_t k = 0; k < holders[q].size(); ++k) {
        out.unit_q[holders[q][k]] = split.q[k];
      }
    }
    for (const auto u : isl_units) {
      const auto& us = tpl.units[u];
      if (!holds(u)) {
        // a PQ unit: its scheduled Q (block_data)
        double qu = us.ratio * bd.unit_p[u];
        if (us.ratio == 0.0) {
          qu = std::clamp(0.0,
                          std::isnan(us.qmin) ? -inf_v : us.qmin,
                          std::isnan(us.qmax) ? inf_v : us.qmax);
        }
        out.unit_q[u] = qu;
      }
    }
  }

  /// Reactive range of a PV unit at output p.
  [[nodiscard]] static std::pair<double, double> q_range(const UnitSpec& u,
                                                         double p) noexcept
  {
    const double cap = std::isnan(u.smax)
        ? inf_v
        : std::sqrt(std::max((u.smax * u.smax) - (p * p), 0.0));
    return {std::isnan(u.qmin) ? -cap : u.qmin,
            std::isnan(u.qmax) ? cap : u.qmax};
  }

  /// Solve one block (islands, Q limits, shunt control); `v_prev` is the
  /// warm start (empty: flat).
  BlockSolution solve_block(const StageTemplate& tpl,
                            const BlockData& bd,
                            std::span<const acpf::Complex> v_prev,
                            BlockReport& rep,
                            AcWorkspace& ws,
                            acpf::ColdStart cold,
                            const std::vector<Svc>* svc = nullptr,
                            bool ldf_mag = false) const
  {
    const auto nb = m_buses_.size();
    BlockSolution out;
    out.v.assign(nb, acpf::Complex {nan_v, nan_v});
    const auto nbr = tpl.branches.size();
    out.s_from.assign(nbr, acpf::Complex {nan_v, nan_v});
    out.s_to.assign(nbr, acpf::Complex {nan_v, nan_v});
    out.isq.assign(nbr, nan_v);
    out.loss.assign(nbr, 0.0);
    out.svc_q.assign(svc != nullptr ? svc->size() : 0, nan_v);
    if (m_cfg_.emit_operating_points) {
      out.unit_p.assign(tpl.units.size(), nan_v);
      out.unit_q.assign(tpl.units.size(), nan_v);
      out.bus_b.assign(nb, nan_v);
      out.bus_slack.assign(nb, 0);
      out.cap_steps.assign(tpl.caps.size(), -1);
    }
    // islands of the in-service branches (union-find)
    std::vector<int> parent(nb);
    std::ranges::iota(parent, 0);
    const auto find = [&](int x)
    {
      while (parent[static_cast<std::size_t>(x)] != x) {
        auto& p = parent[static_cast<std::size_t>(x)];
        p = parent[static_cast<std::size_t>(p)];
        x = p;
      }
      return x;
    };
    for (std::size_t k = 0; k < nbr; ++k) {
      if (bd.branch_on[k] != 0) {
        const int ra = find(tpl.branches[k].from);
        const int rb = find(tpl.branches[k].to);
        if (ra != rb) {
          parent[static_cast<std::size_t>(ra)] = rb;
        }
      }
    }
    std::map<int, std::vector<int>> islands;
    std::vector<char> touched(nb, 0);
    for (std::size_t k = 0; k < nbr; ++k) {
      if (bd.branch_on[k] != 0) {
        touched[static_cast<std::size_t>(tpl.branches[k].from)] = 1;
        touched[static_cast<std::size_t>(tpl.branches[k].to)] = 1;
      }
    }
    for (std::size_t i = 0; i < nb; ++i) {
      if (touched[i] != 0) {
        islands[find(static_cast<int>(i))].push_back(static_cast<int>(i));
      }
    }
    // shunt steps: fixed banks all in, switched banks with a band start
    // with none (the controller adds them), others all in
    std::vector<int> steps(tpl.caps.size(), 0);
    for (std::size_t c = 0; c < tpl.caps.size(); ++c) {
      steps[c] = tpl.caps[c].controlled ? 0 : tpl.caps[c].nmax;
    }
    rep.converged = true;
    rep.islands = static_cast<int>(islands.size());
    int max_rounds = 1;
    for (const auto& c : tpl.caps) {
      max_rounds += c.controlled && !c.continuous ? c.nmax : 0;
    }
    max_rounds = std::min(max_rounds, 64);
    int island_no = 0;
    for (const auto& [root, members] : islands) {
      std::ignore = root;
      // GTOPT_LU_DUMP_DIR: name the Jacobians of this scenario, stage,
      // block and island (scenarios / stages run in parallel and reuse
      // block uids: without s / t their dumps overwrote each other)
      std::optional<sparse_lu::DumpLabel> dump_label;
      if (sparse_lu::dump_enabled()) {
        dump_label.emplace(ac_check_lu_dump_label(
            bd.su, bd.tu, bd.bu, island_no, members.size()));
      }
      ++island_no;
      if (!solve_island(tpl,
                        bd,
                        members,
                        v_prev,
                        steps,
                        max_rounds,
                        out,
                        rep,
                        ws,
                        cold,
                        svc,
                        ldf_mag))
      {
        rep.converged = false;
      }
    }
    if (!tpl.bus_map.empty()) {
      merged_bus_results(tpl, bd, out);
    }
    return out;
  }

  /// Tie merge: a merged planning bus takes the voltage of its AC bus
  /// (its shunt was summed there), and each merged tie the flow of the
  /// bus balance of its planning buses — scheduled injection, the
  /// units' AC slack share, minus the AC flows out over the kept
  /// branches (acpf::merged_tie_flows).  The tie flows need the units'
  /// AC P, i.e. the operating point (`ac_check_emit_operating_points`).
  static void merged_bus_results(const StageTemplate& tpl,
                                 const BlockData& bd,
                                 BlockSolution& out)
  {
    const auto nb = tpl.bus_map.size();
    for (std::size_t i = 0; i < nb; ++i) {
      const auto r = static_cast<std::size_t>(tpl.bus_map[i]);
      if (r == i) {
        continue;
      }
      out.v[i] = out.v[r];
      if (!out.bus_b.empty()) {
        out.bus_b[i] = std::isnan(out.v[r].real()) ? nan_v : 0.0;
        out.bus_slack[i] = 0;
      }
    }
    if (out.unit_p.empty() || bd.p_sched.size() != nb) {
      return;
    }
    std::vector<double> net_out = bd.p_sched;
    for (std::size_t u = 0; u < tpl.units.size(); ++u) {
      const double pac = out.unit_p[u];
      if (bd.unit_on[u] != 0 && std::isfinite(pac)) {
        net_out[static_cast<std::size_t>(tpl.units[u].orig_bus)] +=
            pac - bd.unit_p[u];
      }
    }
    for (std::size_t k = 0; k < tpl.branches.size(); ++k) {
      if (bd.branch_on[k] == 0 || std::isnan(out.s_from[k].real())) {
        continue;
      }
      const auto& br = tpl.branches[k];
      net_out[static_cast<std::size_t>(br.orig_from)] -= out.s_from[k].real();
      net_out[static_cast<std::size_t>(br.orig_to)] -= out.s_to[k].real();
    }
    out.tie_p = acpf::merged_tie_flows(
        tpl.bus_map, tpl.ties, net_out, nullptr, bd.tie_w);
    for (std::size_t t = 0; t < tpl.ties.size(); ++t) {
      const auto r = static_cast<std::size_t>(
          tpl.bus_map[static_cast<std::size_t>(tpl.ties[t].orig_from)]);
      if (std::isnan(out.v[r].real()) || bd.tie_on[t] == 0) {
        out.tie_p[t] = nan_v;
      }
    }
  }

  /// Reactive generation of the slack bus above its units' range [MVAr]
  /// (0 when within it, or the slack is not voltage-regulated).
  [[nodiscard]] static double slack_q_excess(const acpf::Network& net,
                                             const acpf::Result& r)
  {
    const auto sl = static_cast<std::size_t>(net.slack);
    if (!r.converged || sl >= r.s_bus.size() || std::isnan(net.v_set[sl])) {
      return 0.0;
    }
    return std::max(r.s_bus[sl].imag() + net.s_load[sl].imag() - net.q_max[sl],
                    0.0);
  }

  /// `voltage_rows`: linear voltage rows of the island `members` at the
  /// solved point `r` of `net` (into `out.vrows`) for the buses out of
  /// their band and the ones flagged by an earlier check.  `added`
  /// [MVAr at 1 p.u. per island bus] is virtual shunt support in `net`
  /// (an AC-infeasible block made solvable by the reactive candidates):
  /// the row is the linear prediction without it, V⁰ − Σ_j ∂|V|/∂Q_j ·
  /// added_j |V_j|², so the LP must procure that support itself.
  void add_voltage_rows(const acpf::Network& net,
                        const acpf::Result& r,
                        const std::vector<int>& members,
                        std::span<const double> added,
                        BlockSolution& out,
                        std::span<const char> held = {}) const
  {
    if (!m_cfg_.voltage_rows || m_cfg_.mode != AcCheckMode::derate
        || !r.converged)
    {
      return;
    }
    const auto n = members.size();
    std::vector<int> targets;
    for (std::size_t q = 0; q < n; ++q) {
      const auto& b = m_buses_[static_cast<std::size_t>(members[q])]->bus();
      const double vm = std::abs(r.v[q]);
      const bool out_band = (b.vmin_pu && vm < *b.vmin_pu - 1e-4)
          || (b.vmax_pu && vm > *b.vmax_pu + 1e-4);
      const bool supported = q < added.size() && std::abs(added[q]) > 0.0;
      if (out_band || supported || m_vflag_.contains(members[q])) {
        if (q < held.size() && held[q] != 0) {
          // a continuous bank with headroom holds the bus: no row
          out.vrows.emplace_back(
              members[q], vm, std::vector<std::tuple<int, double, double>> {});
          continue;
        }
        targets.push_back(static_cast<int>(q));
      }
    }
    if (targets.empty()) {
      return;
    }
    std::vector<char> done(n, 0);
    for (auto& vs :
         acpf::voltage_sensitivities(net, r, targets, /*prune=*/1e-4))
    {
      if (vs.terms.empty()) {
        continue;
      }
      done[static_cast<std::size_t>(vs.bus)] = 1;
      double v0 = std::abs(r.v[static_cast<std::size_t>(vs.bus)]);
      for (auto& [j, dp, dq] : vs.terms) {
        const auto uj = static_cast<std::size_t>(j);
        if (uj < added.size() && std::abs(added[uj]) > 0.0) {
          v0 -= dq * added[uj] * std::norm(r.v[uj]);
        }
        j = members[uj];
      }
      out.vrows.emplace_back(
          members[static_cast<std::size_t>(vs.bus)], v0, std::move(vs.terms));
    }
    // a target held at its |V| (a unit, the slack, a continuous bank):
    // no sensitivity; an empty row releases the row of an earlier AC
    // point, whose linearization no longer holds
    for (const int q : targets) {
      const auto uq = static_cast<std::size_t>(q);
      if (done[uq] == 0 && (net.is_pv(q) || q == net.slack)) {
        out.vrows.emplace_back(members[uq],
                               std::abs(r.v[uq]),
                               std::vector<std::tuple<int, double, double>> {});
      }
    }
  }

  /// Size shunt support for an AC-infeasible island: add the largest
  /// mismatch (rounded up to `reactive_step`) at the lowest-|V| PQ bus
  /// of the best Newton iterate, until Newton converges with every
  /// bus at or above its `vmin_pu` (0.9 when unset) and the slack
  /// unit's Q within its range (shunt at the slack bus); 60 rounds at
  /// most.
  /// Returns the supported point (network with the added shunts, its
  /// solution, the shunts [MVAr at 1 p.u.]) when one was found.
  std::optional<std::tuple<acpf::Network, acpf::Result, std::vector<double>>>
  propose_reactive(acpf::Network net,
                   const acpf::Result& failed,
                   const std::vector<int>& members,
                   BlockReport& rep) const
  {
    const double step = m_cfg_.reactive_step;
    std::vector<double> added(members.size(), 0.0);
    std::vector<char> pv_site(members.size(), 0);
    acpf::Result r = failed;
    const auto vmin_of = [&](std::size_t q)
    {
      return m_buses_[static_cast<std::size_t>(members[q])]
          ->bus()
          .vmin_pu.value_or(0.9);
    };
    const auto vmax_of = [&](std::size_t q)
    {
      return m_buses_[static_cast<std::size_t>(members[q])]
          ->bus()
          .vmax_pu.value_or(1.1);
    };
    for (int round = 0; round < 60; ++round) {
      const auto& v = r.converged ? r.v : r.best_v;
      // the PQ bus furthest below its band (lowest |V| without one);
      // at a converged point also above it (a reactor)
      std::size_t worst = members.size();
      double worst_gap = r.converged ? 1e-6 : -inf_v;
      bool over = false;
      for (std::size_t q = 0; q < v.size() && q < members.size(); ++q) {
        // a PV bus held at a Q limit lost its |V| control: a site like a
        // free PQ bus (`ac_check_reactive_candidates_pv`), capacitive at
        // qmax, inductive at qmin
        const int lim =
            m_cfg_.candidates_pv && q < r.q_limited.size() ? r.q_limited[q] : 0;
        if (std::cmp_equal(q, net.slack)
            || (!std::isnan(net.v_set[q]) && lim == 0))
        {
          continue;  // regulated or slack: no shunt needed there
        }
        const bool pv = !std::isnan(net.v_set[q]);
        const double vm = std::abs(v[q]);
        const double gap = vmin_of(q) - vm;
        if (std::isfinite(gap) && gap > worst_gap && (!pv || lim > 0)) {
          worst_gap = gap;
          worst = q;
          over = false;
        }
        if (const double hi = vm - vmax_of(q); r.converged && std::isfinite(hi)
            && hi > worst_gap && (!pv || lim < 0))
        {
          worst_gap = hi;
          worst = q;
          over = true;
        }
      }
      if (worst < members.size() && !std::isnan(net.v_set[worst])) {
        pv_site[worst] = 1;
      }
      if (over) {
        added[worst] -= step;
        net.b_shunt[worst] -= step;
        r = acpf::solve(net,
                        {
                            .method = acpf::Method::newton,
                            .tolerance = m_cfg_.tolerance,
                            .max_iterations = 50,
                            .q_limits = m_cfg_.q_limits,
                            .q_limits_retry = m_cfg_.q_limits_retry,
                        });
        continue;
      }
      if (r.converged && worst == members.size()) {
        // voltages in band: the slack unit's Q must be within its range
        // too; a shunt at the slack bus (|V| fixed) removes Q/|V|² of it
        const double excess = slack_q_excess(net, r);
        if (!(excess > 1e-6)) {
          rep.reactive_ok = true;
          break;
        }
        const auto sl = static_cast<std::size_t>(net.slack);
        const double dq =
            std::ceil(excess / std::max(std::norm(r.v[sl]), 0.25) / step)
            * step;
        added[sl] += dq;
        net.b_shunt[sl] += dq;
        r = acpf::solve(net,
                        {
                            .method = acpf::Method::newton,
                            .tolerance = m_cfg_.tolerance,
                            .max_iterations = 50,
                            .q_limits = m_cfg_.q_limits,
                            .q_limits_retry = m_cfg_.q_limits_retry,
                        });
        continue;
      }
      if (worst == members.size()) {
        break;  // no PQ bus to support
      }
      const double mis = std::isfinite(r.max_mismatch) ? r.max_mismatch : step;
      const double dq =
          std::max(step, std::ceil(std::max(mis, 0.0) / step) * step);
      added[worst] += dq;
      net.b_shunt[worst] += dq;
      r = acpf::solve(net,
                      {
                          .method = acpf::Method::newton,
                          .tolerance = m_cfg_.tolerance,
                          .max_iterations = 50,
                          .q_limits = m_cfg_.q_limits,
                          .q_limits_retry = m_cfg_.q_limits_retry,
                      });
    }
    for (std::size_t q = 0; q < added.size(); ++q) {
      if (std::abs(added[q]) > 0.0) {
        const auto& name =
            m_buses_[static_cast<std::size_t>(members[q])]->bus().name;
        rep.reactive.emplace_back(name, added[q]);
        // the slack's bank stays in service; a bank at a Q-limited PV
        // bus switches (it widens the units' range)
        if (!std::isnan(net.v_set[q]) && pv_site[q] == 0) {
          rep.reactive_fixed.push_back(name);
        }
      }
    }
    if (!rep.reactive_ok || !r.converged) {
      return std::nullopt;
    }
    return std::tuple {std::move(net), std::move(r), std::move(added)};
  }

  /// Q of the island's shunt banks at the solved point (`rep.shunts`):
  /// a stepped bank q_step·steps·|V|², a continuous one its share (by
  /// size) of its bus's Q beyond the units' range.
  void report_shunts(const StageTemplate& tpl,
                     const std::vector<std::size_t>& isl_caps,
                     const std::vector<int>& local,
                     const std::vector<int>& steps,
                     const acpf::Network& net,
                     const acpf::Result& r,
                     const std::vector<char>& svc_bus,
                     const std::vector<double>& svc_b,
                     const std::vector<double>& gen_qmin,
                     const std::vector<double>& gen_qmax,
                     BlockReport& rep) const
  {
    const auto& caps = m_system_.elements<CapacitorLP>();
    std::map<std::size_t, double> size_at;  // continuous size per bus
    // signed range of the continuous banks per bus
    std::map<std::size_t, std::pair<double, double>> range_at;
    for (const auto c : isl_caps) {
      const auto& cs = tpl.caps[c];
      if (cs.continuous) {
        const auto uq =
            static_cast<std::size_t>(local[static_cast<std::size_t>(cs.bus)]);
        size_at[uq] += std::abs(cs.qmax);
        range_at[uq].first += std::min(cs.qmax, 0.0);
        range_at[uq].second += std::max(cs.qmax, 0.0);
      }
    }
    for (const auto c : isl_caps) {
      const auto& cs = tpl.caps[c];
      const auto uq =
          static_cast<std::size_t>(local[static_cast<std::size_t>(cs.bus)]);
      double q = 0.0;
      if (cs.continuous) {
        const double qg = r.s_bus[uq].imag() + net.s_load[uq].imag();
        // the bus's Q beyond its units' range (all of it at a bank-held
        // bus), shared by size
        double beyond = qg;
        if (svc_bus[uq] == 2) {
          beyond = svc_b[uq] * std::norm(r.v[uq]);
        } else if (svc_bus[uq] == 3) {
          // a calibration SVC holds the bus: the banks give their range
          const double v2 = std::norm(r.v[uq]);
          const auto [lo, hi] = range_at[uq];
          beyond = std::clamp(qg, lo * v2, hi * v2);
        } else if (svc_bus[uq] == 0) {
          beyond = std::max(qg - gen_qmax[uq], 0.0)
              + std::min(qg - gen_qmin[uq], 0.0);
        }
        const double total = size_at[uq];
        q = total > 0.0 ? beyond * std::abs(cs.qmax) / total : 0.0;
      } else {
        q = cs.q_step * steps[c] * std::norm(r.v[uq]);
      }
      if (!(std::abs(q) > 0.0) && !(std::abs(cs.qmax) > 0.0) && steps[c] == 0) {
        continue;
      }
      rep.shunts.push_back({
          .cap = cs.dyn >= 0 ? m_dyn_[static_cast<std::size_t>(cs.dyn)].name
                             : caps[cs.cap].capacitor().name,
          .bus = m_buses_[static_cast<std::size_t>(cs.bus)]->bus().name,
          .q_mvar = q,
          .qmax_mvar = cs.continuous ? cs.qmax : cs.q_step * cs.nmax,
          .continuous = cs.continuous,
          .v_pu = std::abs(r.v[uq]),
      });
    }
  }

  /// `vmin_floor`: a converged Newton solution with an energised bus
  /// below the floor is a low-voltage branch (the lower of the two
  /// power-flow solutions of a loaded corridor), not the operating
  /// point: it is turned into a failed solve whose best iterate is that
  /// solution, so it is redone from a higher-voltage start and never
  /// reaches the derate, the loss targets or the voltage rows.
  void reject_low_voltage(acpf::Result& r,
                          const std::vector<int>& members,
                          BlockReport& rep) const
  {
    const double floor = m_cfg_.vmin_floor;
    if (!r.converged || !(floor > 0.0)) {
      return;
    }
    std::size_t worst = r.v.size();
    double vm_min = floor;
    for (std::size_t q = 0; q < r.v.size(); ++q) {
      const double vm = std::abs(r.v[q]);
      if (std::isfinite(vm) && vm < vm_min) {
        vm_min = vm;
        worst = q;
      }
    }
    if (worst == r.v.size()) {
      return;
    }
    ++rep.low_voltage;
    r.converged = false;
    r.best_v = r.v;
    r.max_mismatch = 0.0;
    r.mismatch_bus = -1;
    r.message = std::format(
        "low-voltage Newton branch: |V| {:.4f} p.u. at '{}' below "
        "ac_check_vmin_floor {}",
        vm_min,
        m_buses_[static_cast<std::size_t>(members[worst])]->bus().name,
        floor);
  }

  /// `ac_check_validator = opf`: the island's minimal-redispatch AC-OPF.
  /// Every dispatched unit is an OPF unit within its LP column bounds of
  /// the block (P at the dispatch as P⁰), PV units within their Q range,
  /// PQ units at their fixed Q (already in the load); bus |V| within
  /// `vmin_pu`/`vmax_pu` (else `ac_opf_vmin`/`ac_opf_vmax`); shunt banks
  /// at their current steps; line ratings not imposed (the derate loop
  /// reads the AC flows as with Newton).  The redispatch is reported as
  /// the unit shares, a converged point with P/Q slack as AC-infeasible
  /// (the Q slack sized as reactive support with `reactive_candidates`).
  bool solve_island_opf(const StageTemplate& tpl,
                        const BlockData& bd,
                        const std::vector<int>& members,
                        const std::vector<int>& local,
                        acpf::Network net,
                        const std::vector<std::size_t>& br_idx,
                        const std::vector<std::size_t>& isl_units,
                        const std::vector<int>& steps,
                        const std::vector<acpf::Complex>& start,
                        BlockSolution& out,
                        BlockReport& rep) const
  {
    const auto n = members.size();
    for (std::size_t c = 0; c < tpl.caps.size(); ++c) {
      const int q = local[static_cast<std::size_t>(tpl.caps[c].bus)];
      if (q >= 0) {
        net.b_shunt[static_cast<std::size_t>(q)] +=
            tpl.caps[c].q_step * steps[c];
      }
    }
    acopf::OpfData data;
    data.vmin.resize(n);
    data.vmax.resize(n);
    for (std::size_t q = 0; q < n; ++q) {
      const auto& b = m_buses_[static_cast<std::size_t>(members[q])]->bus();
      data.vmin[q] = b.vmin_pu.value_or(m_cfg_.opf.vmin);
      data.vmax[q] = b.vmax_pu.value_or(m_cfg_.opf.vmax);
    }
    const double big =
        std::min(LinearProblem::DblMax, m_system_.linear_interface().infinity())
        / 2;
    for (const auto u : isl_units) {
      const auto& us = tpl.units[u];
      const int q = local[static_cast<std::size_t>(us.bus)];
      const double p = bd.unit_p[u];
      // the unit leaves the fixed injection: it is an OPF variable
      net.s_load[static_cast<std::size_t>(q)] += acpf::Complex {p, 0.0};
      double qlo = 0.0;
      double qhi = 0.0;
      if (!std::isnan(us.vset)) {
        std::tie(qlo, qhi) = q_range(us, p);
      }
      // an unbounded LP column (± solver infinity) stays at its dispatch
      const auto bounded = [&](double x)
      { return std::isfinite(x) && std::abs(x) < big; };
      const double lo = bd.unit_pmin[u];
      const double hi = bd.unit_pmax[u];
      data.units.push_back({
          .bus = q,
          .pmin = bounded(lo) ? std::min(lo, p) : p,
          .pmax = bounded(hi) ? std::max(hi, p) : p,
          .qmin = qlo,
          .qmax = qhi,
          .p0 = p,
      });
    }
    acopf::WarmStart w;
    if (start.size() == n) {
      w.v = start;
    }
    const auto r =
        acopf::solve(net, data, m_cfg_.opf, start.size() == n ? &w : nullptr);
    rep.iterations += r.iterations;
    const auto name_of = [&](std::size_t q) -> const std::string&
    { return m_buses_[static_cast<std::size_t>(members[q])]->bus().name; };
    if (r.status != acopf::Status::optimal
        && r.status != acopf::Status::infeasible)
    {
      rep.message =
          std::format("AC-OPF {}: {}", acopf::to_string(r.status), r.message);
      return false;
    }
    if (r.status == acopf::Status::infeasible) {
      double sp = 0.0;
      double sq = 0.0;
      for (std::size_t q = 0; q < n; ++q) {
        const double m =
            std::max(std::abs(r.slack_p[q]), std::abs(r.slack_q[q]));
        sp += std::abs(r.slack_p[q]);
        sq += std::abs(r.slack_q[q]);
        if (m > rep.mismatch) {
          rep.mismatch = m;
          rep.mismatch_bus = name_of(q);
        }
      }
      rep.message = std::format(
          "AC-OPF: AC-infeasible (P slack {:.4g} MW, Q slack {:.4g} MVAr)",
          sp,
          sq);
      for (std::size_t q = 0; q < n && q < r.vm.size(); ++q) {
        if (std::isfinite(r.vm[q]) && r.vm[q] < rep.vmin) {
          rep.vmin = r.vm[q];
          rep.vmin_bus = name_of(q);
        }
      }
      if (m_cfg_.reactive_candidates) {
        // the missing Q (> 0) as shunt support at 1 p.u., in steps
        const double step = m_cfg_.reactive_step;
        bool any = false;
        for (std::size_t q = 0; q < n; ++q) {
          if (!(r.slack_q[q] > m_cfg_.opf.tolerance)) {
            continue;
          }
          const double v2 = std::max(r.vm[q] * r.vm[q], 0.25);
          const double dq = std::ceil(r.slack_q[q] / v2 / step) * step;
          net.b_shunt[q] += dq;
          rep.reactive.emplace_back(name_of(q), dq);
          any = true;
        }
        if (any) {
          const auto r2 = acopf::solve(net, data, m_cfg_.opf, &r.warm_out);
          rep.reactive_ok = r2.status == acopf::Status::optimal;
        }
      }
      return false;
    }
    for (std::size_t q = 0; q < n; ++q) {
      out.v[static_cast<std::size_t>(members[q])] = r.v[q];
    }
    for (std::size_t j = 0; j < br_idx.size(); ++j) {
      const auto k = br_idx[j];
      out.s_from[k] = r.s_from[j];
      out.s_to[k] = r.s_to[j];
      const auto vf =
          std::norm(r.v[static_cast<std::size_t>(net.branches[j].from)]);
      out.isq[k] = vf > 0.0 ? std::norm(r.s_from[j]) / vf : 0.0;
      out.loss[k] = (r.s_from[j] + r.s_to[j]).real();
    }
    const auto& gens = m_system_.elements<GeneratorLP>();
    for (std::size_t j = 0; j < isl_units.size(); ++j) {
      const double share = r.redispatch_unit[j];
      rep.slack_mw += share;
      if (std::abs(share) > 1e-6) {
        rep.shares.push_back({
            .unit = gens[tpl.units[isl_units[j]].gen].generator().name,
            .mw = share,
            .beyond = false,
        });
      }
    }
    for (const auto& b : r.binding) {
      using K = acopf::Binding::Kind;
      if (b.kind != K::qmin && b.kind != K::qmax) {
        continue;
      }
      const auto j = static_cast<std::size_t>(b.index);
      const auto u = isl_units[j];
      ++rep.q_limited;
      rep.q_hits.push_back({
          .unit = gens[tpl.units[u].gen].generator().name,
          .bus = name_of(static_cast<std::size_t>(data.units[j].bus)),
          .side = b.kind == K::qmax ? 1 : -1,
          .q = r.qg[j],
      });
    }
    return true;
  }

  bool solve_island(const StageTemplate& tpl,
                    const BlockData& bd,
                    const std::vector<int>& members,
                    std::span<const acpf::Complex> v_prev,
                    std::vector<int>& steps,
                    int max_rounds,
                    BlockSolution& out,
                    BlockReport& rep,
                    AcWorkspace& ws,
                    acpf::ColdStart cold,
                    const std::vector<Svc>* svc = nullptr,
                    bool ldf_mag = false) const
  {
    const auto nb = m_buses_.size();
    std::vector<int> local(nb, -1);
    for (std::size_t q = 0; q < members.size(); ++q) {
      local[static_cast<std::size_t>(members[q])] = static_cast<int>(q);
    }
    const auto n = members.size();
    acpf::Network net;
    net.s_load.assign(n, acpf::Complex {});
    net.b_shunt.assign(n, 0.0);
    net.v_set.assign(n, nan_v);
    net.q_min.assign(n, 0.0);
    net.q_max.assign(n, 0.0);
    if (!tpl.bus_kv.empty()) {
      // LU dump metadata: P / Q in MW / MVAr (p.u. on 1 MVA), |V| on kV
      net.base_mva = 1.0;
      net.v_base_kv.assign(n, 0.0);
      for (std::size_t q = 0; q < n; ++q) {
        const auto i = static_cast<std::size_t>(members[q]);
        net.v_base_kv[q] = i < tpl.bus_kv.size() ? tpl.bus_kv[i] : 0.0;
      }
    }
    std::vector<double> gen_p(n, 0.0);
    std::vector<double> pv_pmax(n, 0.0);
    for (std::size_t q = 0; q < n; ++q) {
      const auto i = static_cast<std::size_t>(members[q]);
      net.s_load[q] = acpf::Complex {-bd.p_inj[i], bd.q_cons[i]};
      net.b_shunt[q] = tpl.b_shunt[i];
    }
    // PV buses and their reactive ranges
    std::vector<std::size_t> isl_units;
    for (std::size_t u = 0; u < tpl.units.size(); ++u) {
      const auto& us = tpl.units[u];
      const int q = local[static_cast<std::size_t>(us.bus)];
      if (q < 0 || bd.unit_on[u] == 0) {
        continue;
      }
      isl_units.push_back(u);
      const auto uq = static_cast<std::size_t>(q);
      gen_p[uq] += bd.unit_p[u];
      if (std::isnan(us.vset) || bd.unit_qscale[u] <= 0.0) {
        continue;
      }
      if (std::isnan(net.v_set[uq])) {
        net.v_set[uq] = us.vset;
      } else if (std::abs(net.v_set[uq] - us.vset) > 1e-9) {
        rep.message = std::format(
            "bus '{}': units with different vset; the first one holds",
            m_buses_[static_cast<std::size_t>(us.bus)]->bus().name);
      }
      auto [lo, hi] = q_range(us, bd.unit_p[u]);
      if (const double built = bd.unit_built[u]; !std::isnan(built)) {
        // expandable (calibration): the share built, a rating-less unit
        // its MVA
        const double k = bd.unit_qscale[u];
        lo = std::isfinite(lo) ? lo * k : -built;
        hi = std::isfinite(hi) ? hi * k : built;
      }
      net.q_min[uq] += lo;
      net.q_max[uq] += hi;
      pv_pmax[uq] += std::isfinite(bd.unit_pmax[u]) ? bd.unit_pmax[u] : 0.0;
    }
    // slack: the reference bus, else the PV bus with the most capacity,
    // else the bus with the most generation
    int slack = -1;
    // the planning bus holding the reference (a merged one under tie
    // merge)
    const auto ref_of = [&](std::size_t q)
    {
      const auto i = static_cast<std::size_t>(members[q]);
      if (m_buses_[i]->bus().reference_theta.has_value()) {
        return static_cast<int>(i);
      }
      return tpl.ref_bus.empty() ? -1 : tpl.ref_bus[i];
    };
    int slack_ref = -1;
    std::string_view why = "ac_check_slack_buses";
    // `ac_check_slack_buses`: the island's listed bus of lowest rank (a
    // planning bus merged into an AC bus counts for it)
    {
      int best_rank = -1;
      for (std::size_t i = 0; i < m_slack_rank_.size(); ++i) {
        const int rank = m_slack_rank_[i];
        if (rank < 0 || (best_rank >= 0 && rank >= best_rank)) {
          continue;
        }
        if (const int q = local[static_cast<std::size_t>(
                tpl.ac_bus(static_cast<int>(i)))];
            q >= 0)
        {
          best_rank = rank;
          slack = q;
          slack_ref = static_cast<int>(i);
        }
      }
    }
    if (slack < 0) {
      why = "reference_theta";
    }
    for (std::size_t q = 0; q < n && slack < 0; ++q) {
      if (const int rb = ref_of(q); rb >= 0) {
        slack = static_cast<int>(q);
        slack_ref = rb;
      }
    }
    if (slack < 0) {
      why = "the PV bus with the most capacity";
      double best = -inf_v;
      for (std::size_t q = 0; q < n; ++q) {
        if (!std::isnan(net.v_set[q]) && pv_pmax[q] > best) {
          best = pv_pmax[q];
          slack = static_cast<int>(q);
        }
      }
    }
    if (slack < 0) {
      why = "the bus with the most generation";
      double best = -inf_v;
      for (std::size_t q = 0; q < n; ++q) {
        if (gen_p[q] > best) {
          best = gen_p[q];
          slack = static_cast<int>(q);
        }
      }
    }
    log_slack(
        slack_ref >= 0 ? slack_ref : members[static_cast<std::size_t>(slack)],
        why,
        n);
    const auto us_slack = static_cast<std::size_t>(slack);
    net.slack = slack;
    const auto& sbus = m_buses_[static_cast<std::size_t>(
        slack_ref >= 0 ? slack_ref : members[us_slack])];
    net.v_slack = !std::isnan(net.v_set[us_slack])
        ? net.v_set[us_slack]
        : sbus->bus().reference_voltage.value_or(1.0);
    // distributed slack over the dispatched units of the island
    if (m_cfg_.slack != AcCheckSlack::single) {
      net.participation.assign(n, 0.0);
      for (const auto u : isl_units) {
        const double p = bd.unit_p[u];
        const double pmax = bd.unit_pmax[u];
        if (!(p > 1e-9) || !std::isfinite(pmax)) {
          continue;
        }
        const double w = m_cfg_.slack == AcCheckSlack::headroom
            ? std::max(pmax - p, 0.0)
            : std::max(pmax, 0.0);
        net.participation[static_cast<std::size_t>(
            local[static_cast<std::size_t>(tpl.units[u].bus)])] += w;
      }
      if (!net.distributed()) {
        net.participation.clear();
      }
    }
    std::vector<std::size_t> br_idx;
    for (std::size_t k = 0; k < tpl.branches.size(); ++k) {
      const auto& br = tpl.branches[k];
      if (bd.branch_on[k] == 0 || local[static_cast<std::size_t>(br.from)] < 0)
      {
        continue;
      }
      br_idx.push_back(k);
      net.branches.push_back({
          .from = local[static_cast<std::size_t>(br.from)],
          .to = local[static_cast<std::size_t>(br.to)],
          .r = br.r,
          .x = br.x,
          // the solved tap of an optimised (LinDistFlow) transformer
          .tap = (bd.tap.empty() || std::isnan(bd.tap[k])) ? br.tap : bd.tap[k],
          .b = br.b,
          .shift = bd.shift.empty() ? br.shift : bd.shift[k],
      });
    }
    // `ac_check_cold_start = ldf`: the LP's LinDistFlow magnitudes
    std::vector<double> vm;
    if (ldf_mag && v_prev.empty() && !bd.vm_ldf.empty()) {
      vm.assign(n, nan_v);
      for (std::size_t q = 0; q < n; ++q) {
        vm[q] = bd.vm_ldf[static_cast<std::size_t>(members[q])];
      }
    }
    // calibration SVCs: PQ buses held at |V| with unlimited Q
    const auto nsvc = svc != nullptr ? svc->size() : 0;
    std::vector<int> svc_local(nsvc, -1);
    for (std::size_t k = 0; k < nsvc; ++k) {
      const int q = local[static_cast<std::size_t>((*svc)[k].first)];
      if (q < 0 || q == slack || net.is_pv(q)) {
        continue;
      }
      const auto uq = static_cast<std::size_t>(q);
      net.v_set[uq] = (*svc)[k].second;
      net.q_min[uq] = -inf_v;
      net.q_max[uq] = inf_v;
      svc_local[k] = q;
    }
    std::vector<acpf::Complex> start;
    if (!v_prev.empty()) {
      start.resize(n);
      for (std::size_t q = 0; q < n; ++q) {
        start[q] = v_prev[static_cast<std::size_t>(members[q])];
      }
    }
    // the calibration solves (svc set, empty for the base point) stay
    // on the power flow: the virtual SVCs read its bus Q
    if (m_cfg_.validator == AcValidator::opf && svc == nullptr) {
      return solve_island_opf(tpl,
                              bd,
                              members,
                              local,
                              net,
                              br_idx,
                              isl_units,
                              steps,
                              start,
                              out,
                              rep);
    }
    // shunt banks of the island
    std::vector<std::size_t> isl_caps;
    for (std::size_t c = 0; c < tpl.caps.size(); ++c) {
      if (local[static_cast<std::size_t>(tpl.caps[c].bus)] >= 0) {
        isl_caps.push_back(c);
      }
    }
    // continuous banks: a PQ bus is held at the band edge (vmin of a
    // capacitor, vmax of a reactor) by Q in [min(0, qmax), max(0, qmax)]
    // ·|V|²; a bank beyond its range is saturated (its full size, or
    // none, a fixed shunt whose Q follows |V|²) and the flow re-solved.
    // At a PV / slack bus the banks widen its units' Q range.
    // svc_bus: 1 held by a bank, 2 the bank saturated, 3 held by a
    // calibration SVC (the banks first)
    std::vector<char> svc_bus(n, 0);
    std::vector<double> svc_hi(n, 0.0);
    std::vector<double> svc_lo(n, 0.0);
    std::vector<double> svc_b(n, 0.0);
    const auto gen_qmin = net.q_min;
    const auto gen_qmax = net.q_max;
    bool any_svc = false;
    for (const auto c : isl_caps) {
      const auto& cs = tpl.caps[c];
      if (!cs.continuous || !(std::abs(cs.qmax) > 0.0)) {
        continue;
      }
      const auto uq =
          static_cast<std::size_t>(local[static_cast<std::size_t>(cs.bus)]);
      // the edge it holds: vmin of a capacitor, vmax of a reactor (the
      // other one when unset)
      const double lo_edge = std::isnan(cs.vmin) ? cs.vmax : cs.vmin;
      const double hi_edge = std::isnan(cs.vmax) ? cs.vmin : cs.vmax;
      const double target = cs.qmax > 0.0 ? lo_edge : hi_edge;
      if (std::ranges::contains(svc_local, static_cast<int>(uq))) {
        // a calibration SVC holds the bus: the bank is used first, the
        // SVC's Q is the rest (svc_q)
        svc_bus[uq] = 3;
        svc_lo[uq] += std::min(cs.qmax, 0.0);
        svc_hi[uq] += std::max(cs.qmax, 0.0);
        continue;
      }
      const bool held = std::cmp_equal(uq, slack) || !std::isnan(net.v_set[uq]);
      if (!held || svc_bus[uq] != 0) {
        if (svc_bus[uq] == 0) {
          net.v_set[uq] = target;
          svc_bus[uq] = 1;
        }
        // its range is checked here, not by the PV -> PQ switching
        net.q_min[uq] = -inf_v;
        net.q_max[uq] = inf_v;
        svc_lo[uq] += std::min(cs.qmax, 0.0);
        svc_hi[uq] += std::max(cs.qmax, 0.0);
      } else {
        net.q_min[uq] += std::min(cs.qmax, 0.0);
        net.q_max[uq] += std::max(cs.qmax, 0.0);
      }
      any_svc = true;
    }
    const auto base_shunt = net.b_shunt;
    acpf::Result r;
    int rounds = 0;
    bool all_in = false;
    for (;;) {
      net.b_shunt = base_shunt;
      for (const auto c : isl_caps) {
        net.b_shunt[static_cast<std::size_t>(
            local[static_cast<std::size_t>(tpl.caps[c].bus)])] +=
            tpl.caps[c].q_step * steps[c];
      }
      for (std::size_t q = 0; q < n; ++q) {
        net.b_shunt[q] += svc_b[q];
      }
      r = ws.solver(members.front())
              .solve(net,
                     {
                         .method = acpf::Method::newton,
                         .tolerance = m_cfg_.tolerance,
                         .max_iterations = 50,
                         .v_start = start,
                         .cold_start = cold,
                         .vm_start = vm,
                         .q_limits = m_cfg_.q_limits,
                         .q_limits_retry = m_cfg_.q_limits_retry,
                         .workspace = &ws.newton_ws(members.front()),
                     });
      rep.iterations += r.iterations;
      reject_low_voltage(r, members, rep);
      if (r.converged && any_svc) {
        // a bank-held bus at its Q limit: the bank is saturated, its
        // full size (or none) a fixed shunt whose Q follows |V|²
        bool saturated = false;
        for (std::size_t q = 0; q < n; ++q) {
          if (svc_bus[q] != 1) {
            continue;
          }
          const double qg = r.s_bus[q].imag() + net.s_load[q].imag();
          const double v2 = std::norm(r.v[q]);
          const double tol = 1e-6 * std::max(1.0, svc_hi[q] - svc_lo[q]);
          int side = 0;
          if (qg > (svc_hi[q] * v2) + tol) {
            side = 1;
          } else if (qg < (svc_lo[q] * v2) - tol) {
            side = -1;
          }
          if (side != 0) {
            svc_b[q] = side > 0 ? svc_hi[q] : svc_lo[q];
            net.v_set[q] = nan_v;
            net.q_min[q] = 0.0;
            net.q_max[q] = 0.0;
            svc_bus[q] = 2;
            saturated = true;
          }
        }
        if (saturated) {
          start = r.v;
          continue;
        }
      }
      if (!r.converged && !all_in) {
        // a collapse with support left: every controlled capacitor in
        // (reactor out), then the band control steps them back
        all_in = true;
        bool any = false;
        for (const auto c : isl_caps) {
          const auto& cs = tpl.caps[c];
          const int want = cs.q_step > 0.0 ? cs.nmax : 0;
          if (cs.controlled && !cs.continuous && steps[c] != want) {
            steps[c] = want;
            any = true;
          }
        }
        if (any) {
          start = {};
          continue;
        }
      }
      if (!r.converged || rounds >= max_rounds) {
        break;
      }
      // one step per controlled bank towards its band
      bool moved = false;
      for (const auto c : isl_caps) {
        const auto& cs = tpl.caps[c];
        if (!cs.controlled || cs.continuous) {
          continue;
        }
        const double vm = std::abs(r.v[static_cast<std::size_t>(
            local[static_cast<std::size_t>(cs.bus)])]);
        const bool low = !std::isnan(cs.vmin) && vm < cs.vmin;
        const bool high = !std::isnan(cs.vmax) && vm > cs.vmax;
        // raising |V|: more capacitor steps, fewer reactor steps
        int d = 0;
        if (low) {
          d = cs.q_step > 0.0 ? 1 : -1;
        } else if (high) {
          d = cs.q_step > 0.0 ? -1 : 1;
        }
        const int nn = steps[c] + d;
        if (d != 0 && nn >= 0 && nn <= cs.nmax) {
          steps[c] = nn;
          moved = true;
        }
      }
      if (!moved) {
        break;
      }
      ++rounds;
      start = r.v;
    }
    rep.shunt_rounds = std::max(rep.shunt_rounds, rounds);
    if (!r.converged) {
      rep.message = r.message;
      if (m_cfg_.reactive_candidates && svc == nullptr) {
        if (const auto sup = propose_reactive(net, r, members, rep)) {
          // the AC-infeasible block's rows from its supported point
          const auto& [snet, sr, added] = *sup;
          add_voltage_rows(snet, sr, members, added, out);
        }
      }
      // diagnostics of the best Newton iterate
      if (std::isfinite(r.max_mismatch) && r.max_mismatch > rep.mismatch) {
        rep.mismatch = r.max_mismatch;
        if (r.mismatch_bus >= 0) {
          rep.mismatch_bus =
              m_buses_[static_cast<std::size_t>(
                           members[static_cast<std::size_t>(r.mismatch_bus)])]
                  ->bus()
                  .name;
        }
      }
      for (std::size_t q = 0; q < r.best_v.size() && q < n; ++q) {
        if (svc != nullptr) {
          // calibration reads the best iterate (the check's outputs skip
          // a non-converged block)
          out.v[static_cast<std::size_t>(members[q])] = r.best_v[q];
        }
        const double vm = std::abs(r.best_v[q]);
        if (std::isfinite(vm) && vm < rep.vmin) {
          rep.vmin = vm;
          rep.vmin_bus =
              m_buses_[static_cast<std::size_t>(members[q])]->bus().name;
        }
      }
      return false;
    }
    // reactive candidates also for a converged block below its band or
    // with the slack unit's Q beyond its range
    if (m_cfg_.reactive_candidates && svc == nullptr) {
      bool low = false;
      for (std::size_t q = 0; q < n && !low; ++q) {
        const auto& b = m_buses_[static_cast<std::size_t>(members[q])]->bus();
        const double vm = std::abs(r.v[q]);
        low = (b.vmin_pu.has_value() && vm < *b.vmin_pu - 1e-6)
            || (b.vmax_pu.has_value() && vm > *b.vmax_pu + 1e-6
                && std::isnan(net.v_set[q]) && !std::cmp_equal(q, slack));
      }
      if (low || slack_q_excess(net, r) > 1e-6) {
        std::ignore = propose_reactive(net, r, members, rep);
      }
    }
    // results back to the global indices
    for (std::size_t q = 0; q < n; ++q) {
      out.v[static_cast<std::size_t>(members[q])] = r.v[q];
    }
    report_shunts(tpl,
                  isl_caps,
                  local,
                  steps,
                  net,
                  r,
                  svc_bus,
                  svc_b,
                  gen_qmin,
                  gen_qmax,
                  rep);
    // buses a continuous bank holds (or would hold: idle within band)
    std::vector<char> held(n, 0);
    for (std::size_t q = 0; q < n; ++q) {
      const auto& b = m_buses_[static_cast<std::size_t>(members[q])]->bus();
      const double vm = std::abs(r.v[q]);
      const bool in_band = (!b.vmin_pu || vm >= *b.vmin_pu - 1e-4)
          && (!b.vmax_pu || vm <= *b.vmax_pu + 1e-4);
      held[q] =
          svc_bus[q] == 1 || (svc_bus[q] == 2 && svc_b[q] == 0.0 && in_band)
          ? 1
          : 0;
    }
    if (svc == nullptr) {
      add_voltage_rows(net, r, members, {}, out, held);
    }
    // a calibration SVC supplies what the bus's continuous banks do not
    // (the banks are used first)
    for (std::size_t k = 0; k < nsvc; ++k) {
      if (const int q = svc_local[k]; q >= 0) {
        const auto uq = static_cast<std::size_t>(q);
        const double qg = r.s_bus[uq].imag() + net.s_load[uq].imag();
        const double v2 = std::norm(r.v[uq]);
        out.svc_q[k] = qg - std::clamp(qg, svc_lo[uq] * v2, svc_hi[uq] * v2);
      }
    }
    for (std::size_t j = 0; j < br_idx.size(); ++j) {
      const auto k = br_idx[j];
      out.s_from[k] = r.s_from_term[j];
      out.s_to[k] = r.s_to_term[j];
      out.isq[k] = r.isq(static_cast<int>(j));
      out.loss[k] = r.loss[j].real();
    }
    // slack redistribution per unit
    const bool dist = !net.participation.empty();
    const double mismatch = dist
        ? r.slack_p
        : r.s_bus[us_slack].real() + net.s_load[us_slack].real();
    rep.slack_mw += mismatch;
    double wsum = 0.0;
    std::vector<double> weight(isl_units.size(), 0.0);
    for (std::size_t j = 0; j < isl_units.size(); ++j) {
      const auto u = isl_units[j];
      const int q = local[static_cast<std::size_t>(tpl.units[u].bus)];
      const double p = bd.unit_p[u];
      const double pmax = bd.unit_pmax[u];
      if (dist) {
        if (p > 1e-9 && std::isfinite(pmax)) {
          weight[j] = m_cfg_.slack == AcCheckSlack::headroom
              ? std::max(pmax - p, 0.0)
              : std::max(pmax, 0.0);
        }
      } else if (q == slack) {
        weight[j] = std::isfinite(pmax - p) ? std::max(pmax - p, 1e-9) : 1.0;
      }
      wsum += weight[j];
    }
    const auto& gens = m_system_.elements<GeneratorLP>();
    for (std::size_t j = 0; j < isl_units.size(); ++j) {
      if (weight[j] <= 0.0 || wsum <= 0.0) {
        continue;
      }
      const auto u = isl_units[j];
      const double share = mismatch * weight[j] / wsum;
      const double p = bd.unit_p[u] + share;
      const bool beyond =
          p > bd.unit_pmax[u] + 1e-6 || p < bd.unit_pmin[u] - 1e-6;
      rep.shares.push_back({
          .unit = gens[tpl.units[u].gen].generator().name,
          .mw = share,
          .beyond = beyond,
      });
      rep.beyond_limits += beyond ? 1 : 0;
      if (!out.unit_p.empty()) {
        out.unit_p[u] = p;
      }
    }
    if (m_cfg_.emit_operating_points) {
      fill_operating_point(tpl,
                           bd,
                           members,
                           local,
                           isl_units,
                           isl_caps,
                           steps,
                           net,
                           r,
                           slack,
                           out);
    }
    // reactive: Q-limit hits of the PV buses, the slack against its range
    const auto unit_names = [&](std::size_t q)
    {
      std::string s;
      for (const auto u : isl_units) {
        if (std::cmp_equal(local[static_cast<std::size_t>(tpl.units[u].bus)], q)
            && !std::isnan(tpl.units[u].vset))
        {
          s += std::format("{}{}",
                           s.empty() ? "" : "+",
                           gens[tpl.units[u].gen].generator().name);
        }
      }
      return s;
    };
    for (std::size_t q = 0; q < n; ++q) {
      if (svc_bus[q] != 0) {
        continue;  // a continuous bank at its limit: in `shunts`
      }
      const double qg = r.s_bus[q].imag() + net.s_load[q].imag();
      int side = 0;
      if (q < r.q_limited.size() && r.q_limited[q] != 0) {
        side = r.q_limited[q] > 0 ? 1 : -1;
        ++rep.q_limited;
      } else if (std::cmp_equal(q, slack) && !std::isnan(net.v_set[q])) {
        rep.slack_mvar += qg;
        if (std::isfinite(net.q_max[q])) {
          rep.slack_q_over = qg - net.q_max[q];
        }
        if (qg > net.q_max[q] + 1e-6) {
          side = 2;
        } else if (qg < net.q_min[q] - 1e-6) {
          side = -2;
        }
        if (side != 0) {
          ++rep.q_limited;
        }
      }
      if (side != 0) {
        rep.q_hits.push_back({
            .unit = unit_names(q),
            .bus = m_buses_[static_cast<std::size_t>(members[q])]->bus().name,
            .side = side,
            .q = qg,
        });
      }
    }
    return true;
  }

  /// Template data of a (scenario, stage): the block data of the
  /// blocks to solve (`run`), and of the unchecked ones whose derates
  /// a subset extends.
  void prepare(StageJob& job,
               const std::vector<double>& sol,
               const DerateState* st,
               bool subset,
               bool extend,
               std::vector<ExtendEntry>& unchecked)
  {
    const auto& scenario = *job.scenario;
    const auto& stage = *job.stage;
    resolve_caps(job.tpl, stage, sol);
    const auto& blocks = stage.blocks();
    job.data.resize(blocks.size());
    for (std::size_t c = 0; c < blocks.size(); ++c) {
      const auto& block = blocks[c];
      const bool run = !subset
          || m_selected_.contains({scenario.uid(), stage.uid(), block.uid()});
      if (!run && !extend) {
        continue;
      }
      job.data[c] = block_data(job.tpl, scenario, stage, block, sol, st);
      if (run) {
        job.run.push_back(c);
        continue;
      }
      const auto& bd = job.data[c];
      for (std::size_t k = 0; k < job.tpl.branches.size(); ++k) {
        if (bd.branch_on[k] != 0 && bd.rating[k] > 0.0) {
          unchecked.push_back({
              .key = {job.tpl.branches[k].line,
                      scenario.uid(),
                      stage.uid(),
                      bd.bu},
              .rating = bd.rating[k],
              .flow = bd.flow_dc[k],
              .recv = bd.flow_dc[k] >= 0.0 ? job.tpl.branches[k].to
                                           : job.tpl.branches[k].from,
          });
        }
      }
      job.data[c] = {};
    }
    job.sols.resize(blocks.size());
    job.reps.resize(blocks.size());
  }

  /// Solve the `run` blocks of every job on the block pool, in groups
  /// (`ac_check_chunk_mode`): `per_scene` one task per (scenario,
  /// stage), `per_block` one task per block, `chunked` K blocks per
  /// task; within a group the blocks go by net load (demand − VRE),
  /// ties by uid, on one solver workspace.  Every task writes only its
  /// blocks' result slots.  The groups depend on the case and, for the
  /// automatic K of `chunked`, on the pool's thread count; tasks are
  /// submitted most expensive first.
  void solve_jobs(std::vector<StageJob>& jobs)
  {
    struct Task
    {
      StageJob* job {nullptr};
      std::vector<std::size_t> blocks;  ///< in solve order
      LuTally lu {};  ///< this task's LU work (reduced in task order)
    };
    std::vector<Task> tasks;
    for (auto& job : jobs) {
      auto order = job.run;
      const auto net_load = [&](std::size_t c)
      { return job.data[c].demand - job.data[c].vre; };
      std::ranges::stable_sort(order,
                               [&](std::size_t a, std::size_t b)
                               {
                                 const double la = net_load(a);
                                 const double lb = net_load(b);
                                 if (la != lb) {
                                   return la < lb;
                                 }
                                 return job.data[a].bu < job.data[b].bu;
                               });
      const auto n = order.size();
      std::size_t k = n;
      if (m_cfg_.chunk_mode == AcChunkMode::per_block) {
        k = 1;
      } else if (m_cfg_.chunk_mode == AcChunkMode::chunked) {
        k = m_cfg_.chunk_size > 0 ? static_cast<std::size_t>(m_cfg_.chunk_size)
                                  : auto_chunk_size(n, pool_threads());
      }
      k = std::max<std::size_t>(k, 1);
      for (std::size_t lo = 0; lo < n; lo += k) {
        tasks.push_back({
            .job = &job,
            .blocks = {order.begin() + static_cast<std::ptrdiff_t>(lo),
                       order.begin()
                           + static_cast<std::ptrdiff_t>(std::min(lo + k, n))},
        });
      }
    }
    m_pool_tasks_ += static_cast<int>(tasks.size());
    const auto run_task = [this](Task& t)
    {
      auto& job = *t.job;
      AcWorkspace ws;
      ws.backend = m_backend_;
      ws.lu.profile = m_cfg_.lu_profile;
      ws.lu.pivot_mode = m_cfg_.lu_pivot_mode;
      ws.lu.growth_limit = m_cfg_.lu_growth_limit;
      ws.lu.threshold_fallback = m_cfg_.lu_threshold_fallback;
      ws.symbolics = &m_symbolics_;
      std::vector<acpf::Complex> prev;  // the previous converged block
      for (const auto c : t.blocks) {
        auto& rep = job.reps[c];
        const auto t0 = std::chrono::steady_clock::now();
        const auto meta = [&](BlockReport& r)
        {
          r.scenario = job.scenario->uid();
          r.stage = job.stage->uid();
          r.block = job.data[c].bu;
          r.duration = job.data[c].duration;
        };
        meta(rep);
        const auto start = warm_start_for(job, c, prev);
        // starts in order: the warm start, the cold start
        // (`ac_check_cold_start`), a flat start; the next one redoes a
        // solve that diverged, took too long or landed on a low-voltage
        // solution
        // `ldf`: the DC angles on the LP's LinDistFlow magnitudes, then
        // the DC start, then flat
        const bool ldf = m_cfg_.cold_start == AcColdStart::ldf
            && !job.data[c].vm_ldf.empty();
        const bool dc = m_cfg_.cold_start != AcColdStart::flat;
        int attempt = 0;
        if (start.empty() && !ldf) {
          attempt = dc ? 1 : 2;
        }
        int wasted = 0;
        int low_voltage = 0;
        for (;; ++attempt) {
          BlockReport r;
          meta(r);
          r.low_voltage = low_voltage;
          r.warm = !start.empty();  // had a warm start (maybe redone)
          r.dc_start = attempt == 1;
          r.fallback = attempt > 0 && !start.empty();
          r.dc_fallback = attempt == 2 && dc;
          r.wasted_iterations = wasted;
          // (a warm start that cannot be used falls back to the cold
          // one; the last attempt is flat)
          const auto cold =
              (attempt < 2 && dc) ? acpf::ColdStart::dc : acpf::ColdStart::flat;
          job.sols[c] = solve_block(
              job.tpl,
              job.data[c],
              attempt == 0 ? start : std::span<const acpf::Complex> {},
              r,
              ws,
              cold,
              nullptr,
              ldf && attempt == 0);
          rep = std::move(r);
          if (attempt == 2 || !suspicious(rep, job.sols[c])) {
            break;
          }
          if (attempt == 0 && !dc) {
            ++attempt;  // no DC step
          }
          wasted += rep.iterations;
          low_voltage = rep.low_voltage;
        }
        rep.seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
                .count();
        if (rep.converged) {
          prev = job.sols[c].v;
          for (auto& v : prev) {
            if (std::isnan(v.real())) {
              v = acpf::Complex {1.0, 0.0};
            }
          }
        }
      }
      t.lu.add(ws);
    };
    if (m_cfg_.threads == 1 || tasks.size() <= 1) {
      for (auto& t : tasks) {
        run_task(t);
      }
    } else {
      // most expensive first (longest-processing-time order): the cost of
      // a task is its blocks' Newton iterations in the previous check,
      // else its block count; the reduction stays in task order
      std::vector<double> cost(tasks.size(), 0.0);
      for (std::size_t i = 0; i < tasks.size(); ++i) {
        const auto& t = tasks[i];
        for (const auto c : t.blocks) {
          const auto it = m_prev_cost_.find(
              {t.job->scenario->uid(), t.job->stage->uid(), t.job->data[c].bu});
          cost[i] += it != m_prev_cost_.end() ? it->second : 1.0;
        }
      }
      std::vector<std::size_t> by_cost(tasks.size());
      std::ranges::iota(by_cost, std::size_t {0});
      std::ranges::stable_sort(by_cost,
                               [&](std::size_t a, std::size_t b)
                               { return cost[a] > cost[b]; });
      auto& pool = work_pool();
      std::vector<std::future<void>> futures;
      futures.reserve(tasks.size());
      for (const auto i : by_cost) {
        auto& t = tasks[i];
        futures.push_back(
            submit_or_run_inline(pool, [&run_task, &t] { run_task(t); }));
      }
      // joins every task before the first failure propagates
      get_all_futures(futures);
    }
    for (const auto& t : tasks) {
      m_lu_.merge(t.lu);
    }
  }

public:
  [[nodiscard]] const LuTally& lu_tally() const noexcept { return m_lu_; }
  /// Seconds of the serial prepare, the pool, the serial reduction and
  /// Σ block solves; the pool tasks of the last sweep.
  [[nodiscard]] std::array<double, 4> phase_seconds() const noexcept
  {
    return {m_t_prepare_, m_t_pool_, m_t_reduce_, m_t_blocks_};
  }
  [[nodiscard]] int pool_tasks() const noexcept { return m_pool_tasks_; }
  [[nodiscard]] sparse_lu::Backend backend() const noexcept
  {
    return m_backend_;
  }
  [[nodiscard]] const sparse_lu::SymbolicCache& symbolics() const noexcept
  {
    return m_symbolics_;
  }

private:
  /// `scenario` warm starts: the first scenario is solved first and
  /// seeds the same blocks of the others.
  [[nodiscard]] bool seeding() const noexcept
  {
    return (m_cfg_.warm_start == AcWarmStart::automatic
            || m_cfg_.warm_start == AcWarmStart::scenario)
        && m_system_.scene().scenarios().size() > 1;
  }

  /// Threads of the block pool: 1 (sequential), `ac_check_threads`, or
  /// the solver pool's 2 × physical cores.
  [[nodiscard]] static int pool_threads(const AcCheckConfig& cfg) noexcept
  {
    if (cfg.threads == 1) {
      return 1;
    }
    return cfg.threads > 1
        ? cfg.threads
        : static_cast<int>(2 * std::max(physical_concurrency(), 1U));
  }
  [[nodiscard]] int pool_threads() const noexcept
  {
    return pool_threads(m_cfg_);
  }

  /// `chunked` without `ac_check_chunk_size`: about 4 tasks per pool
  /// thread for load balance, K = ⌈n / (4·threads)⌉, but at least 8
  /// blocks (n when fewer) so the warm-start chain of a task pays off.
  /// It depends on the thread count, so do the warm-start chains (and
  /// the results, within the Newton tolerance): set
  /// `ac_check_chunk_size` for bit-identical results across threads.
  [[nodiscard]] static std::size_t auto_chunk_size(std::size_t n,
                                                   int threads) noexcept
  {
    const auto per = 4 * static_cast<std::size_t>(std::max(threads, 1));
    const auto k = std::max<std::size_t>(1, (n + per - 1) / per);
    return std::max(k, std::min<std::size_t>(8, n));
  }

  /// The Newton start of block `c` (empty: flat) by
  /// `ac_check_warm_start`: the same block of the previous check
  /// (`previous_iteration`), the seed scenario's same block of this
  /// check (`scenario`), the previous block of the task
  /// (`neighbor_block`); `auto` takes the first that exists.  Every
  /// source but the task chain was stored before the sweep, read-only
  /// while it runs.
  [[nodiscard]] std::span<const acpf::Complex> warm_start_for(
      const StageJob& job,
      std::size_t c,
      std::span<const acpf::Complex> prev) const
  {
    const auto ws = m_cfg_.warm_start;
    const auto any = ws == AcWarmStart::automatic;
    const auto bu = job.data[c].bu;
    if (any || ws == AcWarmStart::previous_iteration) {
      if (const auto it =
              m_prev_v_.find({job.scenario->uid(), job.stage->uid(), bu});
          it != m_prev_v_.end())
      {
        return it->second;
      }
    }
    if ((any || ws == AcWarmStart::scenario)
        && job.scenario->uid() != m_seed_scenario_)
    {
      if (const auto it = m_seed_v_.find({job.stage->uid(), bu});
          it != m_seed_v_.end())
      {
        return it->second;
      }
    }
    if (any || ws == AcWarmStart::neighbor_block) {
      return prev;  // the task chain (empty: none yet)
    }
    return {};
  }

  /// A warm-started solve to redo from a flat start: not converged, over
  /// `ac_check_warm_max_iterations` Newton iterations, or an energised
  /// bus below `ac_check_vmin_floor` (0.5 p.u. when it is 0; a spurious
  /// low-voltage solution).
  [[nodiscard]] bool suspicious(const BlockReport& rep,
                                const BlockSolution& s) const noexcept
  {
    if (!rep.converged || rep.iterations > m_cfg_.warm_max_iterations) {
      return true;
    }
    const double floor = m_cfg_.vmin_floor > 0.0 ? m_cfg_.vmin_floor : 0.5;
    return std::ranges::any_of(s.v,
                               [floor](const acpf::Complex& v)
                               {
                                 const double m = std::abs(v);
                                 return std::isfinite(m) && m < floor;
                               });
  }

  /// The block pool, made on first use and kept for the derate
  /// iterations: `ac_check_threads` = 0 takes the LP solver pool's
  /// CPU factor (2 × physical cores), N > 1 caps it at N threads; both
  /// with the pool's memory limit and CPU-load dispatch gate.
  AdaptiveWorkPool& work_pool()
  {
    if (!m_pool_) {
      const double factor = m_cfg_.threads > 1
          ? static_cast<double>(m_cfg_.threads)
              / static_cast<double>(std::max(physical_concurrency(), 1U))
          : 2.0;
      m_pool_ = make_solver_work_pool(
          factor,
          /*cpu_threshold_override=*/0.0,
          /*scheduler_interval=*/std::chrono::milliseconds(50),
          /*memory_limit_mb=*/m_system_.options().sddp_pool_memory_limit_mb(),
          /*pool_label=*/"AC check pool");
    }
    return *m_pool_;
  }

  /// `ac_check_blocks = selected`: the representative blocks of the
  /// selectors from the DC dispatch of the first check (fixed for the
  /// derate iterations); ties by (scenario, stage, block) uid.
  void select_blocks(const std::vector<double>& sol)
  {
    std::vector<BlockMetric> metrics;
    bool has_solar = false;
    for (const auto& scenario : m_system_.scene().scenarios()) {
      for (const auto& stage : m_system_.phase().stages()) {
        const auto tpl = stage_template(stage);
        has_solar =
            has_solar || std::ranges::any_of(tpl.units, &UnitSpec::solar);
        double t = 0.0;
        for (const auto& block : stage.blocks()) {
          ++m_horizon_blocks_;
          const auto bd = block_data(tpl, scenario, stage, block, sol, nullptr);
          metrics.push_back({
              .su = scenario.uid(),
              .tu = stage.uid(),
              .bu = block.uid(),
              .demand = bd.demand,
              .vre = bd.vre,
              .solar = bd.solar,
              .flow_load = bd.flow_load,
              .hour = std::fmod(t, 24.0),
          });
          t += block.duration();
        }
      }
    }
    std::map<std::pair<ScenarioUid, StageUid>, std::vector<const BlockMetric*>>
        groups;
    for (const auto& m : metrics) {
      const auto g = m_cfg_.scope == AcSelectionScope::global
          ? std::pair {ScenarioUid {}, StageUid {}}
          : std::pair {m.su, m.tu};
      groups[g].push_back(&m);
    }
    m_selection_rows_ = select_rows(groups, has_solar, m_cfg_);
    for (const auto& r : m_selection_rows_) {
      m_selected_.insert({r.su, r.tu, r.bu});
    }
    SPDLOG_INFO(
        "AC check on {} of {} blocks (selected); use ac_check_blocks=all "
        "for final validation",
        m_selected_.size(),
        m_horizon_blocks_);
    std::map<std::tuple<ScenarioUid, StageUid, BlockUid>, std::string> why;
    for (const auto& r : m_selection_rows_) {
      auto& w = why[{r.su, r.tu, r.bu}];
      w += std::format(
          "{}{} {:.6g}", w.empty() ? "" : ", ", r.selector, r.value);
    }
    std::size_t shown = 0;
    for (const auto& [key, w] : why) {
      if (++shown > 20) {
        SPDLOG_INFO("  ... {} more (ac_check_selected_blocks_*.csv)",
                    why.size() - 20);
        break;
      }
      SPDLOG_INFO("  block s{} t{} b{}: {}",
                  std::get<0>(key),
                  std::get<1>(key),
                  std::get<2>(key),
                  w);
    }
  }

  /// `loss_factors`: the slope [MW per MW of |f|] booked on the line's
  /// flow, c = max(m_AC − m_LP, 0).  m_AC = ∂L/∂P = 2 r |P| t² / |V_a|²
  /// is the marginal series loss of the AC point (r on 1 MVA, the AC
  /// sending-end P and voltage, tap t at bus a): the V² (and, through
  /// the AC flow, Q) correction of the LP's R f² that the tangent at the
  /// LP flow misses.  m_LP = 2 r |f0| is the marginal of the R f² that
  /// the LP's loss model approximates (0 for a lossless line).  The
  /// clamp keeps a loss factor below the LP's own from rewarding flow
  /// (phantom loss arbitrage).
  [[nodiscard]] static double loss_factor(const BranchSpec& br,
                                          const BlockSolution& s,
                                          std::size_t k,
                                          double l_dc,
                                          double f_dc) noexcept
  {
    const auto fa = static_cast<std::size_t>(br.from);
    const auto ta = static_cast<std::size_t>(br.to);
    const bool fwd = s.s_from[k].real() >= 0.0;
    const double p = fwd ? s.s_from[k].real() : s.s_to[k].real();
    const double vs = std::abs(s.v[fwd ? fa : ta]);
    const double t = fwd ? br.tap : 1.0;
    if (!(vs > 1e-3)) {
      return 0.0;
    }
    const double m_ac = 2.0 * br.r * std::abs(p) * t * t / (vs * vs);
    const double m_lp = l_dc > 1e-9 ? 2.0 * br.r * std::abs(f_dc) : 0.0;
    return std::max(m_ac - m_lp, 0.0);
  }

  /// `ac_check_subset_apply = stage | all`: every unchecked block of a
  /// line gets the tightest derate (largest Q_AC / rating) the checked
  /// blocks of its stage (or horizon) found, with no loss booking.  A
  /// pure tightening: limits only shrink, investment is not cut.
  void extend_derates(const std::vector<ExtendEntry>& unchecked,
                      CheckResult& res) const
  {
    const bool per_stage = m_cfg_.subset_apply == AcSubsetApply::stage;
    using Scope = std::tuple<std::size_t, ScenarioUid, StageUid>;
    std::map<Scope, double> qfrac;
    for (const auto& [key, val] : res.lines) {
      const auto& [li_idx, su, tu, bu] = key;
      const auto rating = std::get<0>(val);
      const auto q_ac = std::get<1>(val);
      if (!(rating > 0.0)) {
        continue;
      }
      const Scope sc = per_stage ? Scope {li_idx, su, tu}
                                 : Scope {li_idx, ScenarioUid {}, StageUid {}};
      auto [it, fresh] = qfrac.try_emplace(sc, 0.0);
      it->second = std::max(it->second, std::min(q_ac / rating, 1.0));
    }
    for (const auto& e : unchecked) {
      const auto& [li_idx, su, tu, bu] = e.key;
      const Scope sc = per_stage ? Scope {li_idx, su, tu}
                                 : Scope {li_idx, ScenarioUid {}, StageUid {}};
      const auto it = qfrac.find(sc);
      if (it == qfrac.end() || !(it->second > 0.0)) {
        continue;
      }
      res.lines[e.key] = {
          e.rating,
          e.rating * it->second,
          0.0,
          0.0,
          e.recv,
          0.0,
          e.flow,
          nan_v,
      };
    }
  }

  /// Generator index → its `CommitmentLP` (built on first use).
  [[nodiscard]] const CommitmentLP* commitment_of(std::size_t gen)
  {
    if (!m_commit_built_) {
      m_commit_built_ = true;
      const auto& gens = m_system_.elements<GeneratorLP>();
      for (const auto& c : m_system_.elements<CommitmentLP>()) {
        const auto& id = c.commitment().generator;
        for (std::size_t g = 0; g < gens.size(); ++g) {
          const auto* u = std::get_if<Uid>(&id);
          if ((u != nullptr && gens[g].uid() == *u)
              || (u == nullptr
                  && gens[g].generator().name == std::get<Name>(id)))
          {
            m_commit_of_[g] = &c;
          }
        }
      }
    }
    const auto it = m_commit_of_.find(gen);
    return it == m_commit_of_.end() ? nullptr : it->second;
  }

  /// One block of the operating points (`ac_check_emit_operating_
  /// points`); a block the power flow did not solve has its meta row
  /// (converged = false) only.
  void record_operating_point(const ScenarioLP& scenario,
                              const StageLP& stage,
                              const StageTemplate& tpl,
                              const BlockData& bd,
                              const BlockSolution& s,
                              bool converged)
  {
    const OperatingPoints::Key3 k {
        .scenario = static_cast<int>(scenario.uid()),
        .stage = static_cast<int>(stage.uid()),
        .block = static_cast<int>(bd.bu),
    };
    auto& sha = m_network_sha_[stage.uid()];
    if (sha.empty()) {
      sha = std::format(
          "sha256:{}",
          acpf::network_fingerprint(m_system_, stage, m_cfg_.base_mva).sha256);
    }
    m_ops_.meta.push_back(
        {.k = k,
         .converged = converged,
         .f_base = m_cfg_.f_base > 0.0 ? m_cfg_.f_base : nan_v,
         .network = sha});
    if (!converged || s.bus_b.empty()) {
      return;
    }
    for (std::size_t i = 0; i < m_buses_.size(); ++i) {
      const auto v = s.v[i];
      if (std::isnan(v.real())) {
        continue;
      }
      m_ops_.bus.push_back({
          .k = k,
          .uid = m_buses_[i]->uid(),
          .vm = std::abs(v),
          .va = std::arg(v),
          .slack = s.bus_slack[i] != 0,
          .b_mvar = s.bus_b[i],
      });
    }
    const auto& gens = m_system_.elements<GeneratorLP>();
    const auto sol = m_system_.linear_interface().get_col_sol();
    for (std::size_t u = 0; u < tpl.units.size(); ++u) {
      const auto& us = tpl.units[u];
      int status = bd.unit_on[u] != 0 ? 1 : 0;
      if (status != 0) {
        if (const auto* c = commitment_of(us.gen)) {
          if (const auto col = c->lookup_status_col(scenario, stage, bd.bu)) {
            status = sol[*col] > 0.5 ? 1 : 0;
          }
        }
      }
      const bool solved = !std::isnan(s.unit_p[u]);
      m_ops_.generator.push_back({
          .k = k,
          .uid = gens[us.gen].uid(),
          .status = status,
          .p = op_unit_value(solved, status, s.unit_p[u], bd.unit_p[u], 0.0),
          .q = op_unit_value(solved, status, s.unit_q[u], nan_v, 0.0),
          .vset = us.vset,
      });
    }
    const auto& dems = m_system_.elements<DemandLP>();
    for (std::size_t j = 0; j < bd.dem_idx.size(); ++j) {
      m_ops_.demand.push_back({
          .k = k,
          .uid = dems[bd.dem_idx[j]].uid(),
          .p = bd.dem_p[j],
          .q = bd.dem_q[j],
      });
    }
    const auto& lines = m_system_.elements<LineLP>();
    for (std::size_t b = 0; b < tpl.branches.size(); ++b) {
      const auto& br = tpl.branches[b];
      const auto& line = lines[br.line];
      // the block's angle: a controllable PST's solved α (the stage
      // template carries 0 for it), else the fixed phase_shift_deg
      const auto shift = ac_branch_shift_rad(
          bd.shift, b, br.shift, line.is_controllable_pst());
      if (!shift) {
        SPDLOG_WARN(
            "AC check: controllable PST line '{}' has no solved angle in "
            "block {} (scenario {}, stage {}); exporting the template "
            "shift {} deg",
            line.line().name,
            bd.bu,
            scenario.uid(),
            stage.uid(),
            br.shift * 180.0 / std::numbers::pi);
      }
      m_ops_.line.push_back({
          .k = k,
          .uid = line.uid(),
          .in_service = bd.branch_on[b] != 0,
          .tap = br.tap,
          .shift_deg = shift.value_or(br.shift) * 180.0 / std::numbers::pi,
          .p_lp = bd.branch_on[b] != 0 ? bd.flow_dc[b] : 0.0,
          .p_ac = b < s.s_from.size() ? s.s_from[b].real() : nan_v,
          .q_ac = b < s.s_from.size() ? s.s_from[b].imag() : nan_v,
      });
    }
    // merged LP ties: the LP flow, the AC flow of the bus balance
    for (std::size_t t = 0; t < tpl.ties.size(); ++t) {
      const auto& tie = tpl.ties[t];
      const bool on = t < bd.tie_on.size() && bd.tie_on[t] != 0;
      m_ops_.line.push_back({
          .k = k,
          .uid = lines[tie.line].uid(),
          .in_service = on,
          .tap = tie.br.tap,
          .shift_deg = tie.br.shift * 180.0 / std::numbers::pi,
          .p_lp = on ? bd.tie_flow_dc[t] : 0.0,
          .p_ac = t < s.tie_p.size() ? s.tie_p[t] : nan_v,
          .q_ac = nan_v,
      });
    }
    // DC links: their LP flow, the injections at both ends
    std::vector<char> is_branch(lines.size(), 0);
    for (const auto& br : tpl.branches) {
      is_branch[br.line] = 1;
    }
    for (const auto& tie : tpl.ties) {
      is_branch[tie.line] = 1;
    }
    for (std::size_t l = 0; l < lines.size(); ++l) {
      const auto& line = lines[l];
      if (is_branch[l] != 0 || !line.is_active(stage)) {
        continue;
      }
      const int ia = bus_of(line.line().bus_a);
      const int ib = bus_of(line.line().bus_b);
      const auto* terms = line.ac_terms(scenario, stage, bd.bu);
      if (ia < 0 || ib < 0 || ia == ib || terms == nullptr) {
        continue;
      }
      double pa = 0.0;
      double pb = 0.0;
      for (const auto& [col, ca, cb] : *terms) {
        pa += ca * sol[col];
        pb += cb * sol[col];
      }
      m_ops_.dclink.push_back({
          .k = k,
          .uid = line.uid(),
          .bus_a = m_buses_[static_cast<std::size_t>(ia)]->uid(),
          .bus_b = m_buses_[static_cast<std::size_t>(ib)]->uid(),
          .p_a = pa,
          .p_b = pb,
      });
    }
    const auto& caps = m_system_.elements<CapacitorLP>();
    for (std::size_t c = 0; c < tpl.caps.size(); ++c) {
      const auto& cs = tpl.caps[c];
      if (cs.dyn >= 0) {
        continue;  // the check's own `reactive_invest` banks
      }
      const int n = cs.continuous ? -1 : s.cap_steps[c];
      m_ops_.capacitor.push_back({
          .k = k,
          .uid = caps[cs.cap].uid(),
          .steps = n,
          .q_mvar = n >= 0 ? cs.q_step * n : nan_v,
      });
    }
  }

  void reduce(StageJob& job, bool store, CheckResult& res)
  {
    const auto& scenario = *job.scenario;
    const auto& stage = *job.stage;
    const auto& tpl = job.tpl;
    const auto& lines = m_system_.elements<LineLP>();
    const auto& gens = m_system_.elements<GeneratorLP>();
    const bool keep_prev = m_cfg_.warm_start == AcWarmStart::automatic
        || m_cfg_.warm_start == AcWarmStart::previous_iteration;
    const bool seed = seeding() && scenario.uid() == m_seed_scenario_;
    for (const auto c : job.run) {
      auto& rep = job.reps[c];
      const auto& bd = job.data[c];
      const auto& s = job.sols[c];
      const auto bu = bd.bu;
      for (const auto& [bus, v0, terms] : s.vrows) {
        const auto& b = m_buses_[static_cast<std::size_t>(bus)]->bus();
        res.vrows[{
            static_cast<std::size_t>(bus), scenario.uid(), stage.uid(), bu}] = {
            v0,
            b.vmin_pu.value_or(0.0),
            b.vmax_pu.value_or(inf_v),
            terms,
        };
        m_vflag_.insert(bus);
      }
      res.nr_iterations =
          gtopt::add_sat(res.nr_iterations,
                         gtopt::add_sat(rep.iterations, rep.wasted_iterations));
      res.warm_starts += rep.warm ? 1 : 0;
      res.fallbacks += rep.fallback ? 1 : 0;
      res.dc_starts += rep.dc_start ? 1 : 0;
      res.dc_fallbacks += rep.dc_fallback ? 1 : 0;
      res.low_voltage += rep.low_voltage;
      // the task cost of the next check (submission order only)
      m_prev_cost_[{scenario.uid(), stage.uid(), bu}] =
          std::max(1, rep.iterations + rep.wasted_iterations);
      if (rep.converged && (keep_prev || seed)) {
        // the start of the next check (`previous_iteration`) / of the
        // other scenarios (`scenario`); buses off the island start flat
        auto v = s.v;
        for (auto& x : v) {
          if (std::isnan(x.real())) {
            x = acpf::Complex {1.0, 0.0};
          }
        }
        if (seed) {
          m_seed_v_[{stage.uid(), bu}] = v;
        }
        if (keep_prev) {
          m_prev_v_[{scenario.uid(), stage.uid(), bu}] = std::move(v);
        }
      }
      if (store && m_cfg_.emit_operating_points) {
        record_operating_point(scenario, stage, tpl, bd, s, rep.converged);
      }
      if (!rep.converged) {
        SPDLOG_WARN(
            "AC check: block s{} t{} b{} AC-infeasible ({}): largest "
            "mismatch {:.3f} MW/MVAr at '{}', lowest |V| {:.4f} p.u. at "
            "'{}' (best Newton iterate)",
            rep.scenario,
            rep.stage,
            rep.block,
            rep.message,
            rep.mismatch,
            rep.mismatch_bus,
            std::isfinite(rep.vmin) ? rep.vmin : 0.0,
            rep.vmin_bus);
        res.reports.push_back(std::move(rep));
        continue;
      }
      if (!rep.message.empty()) {
        warn_once(rep.message);
      }
      for (std::size_t i = 0; i < m_buses_.size(); ++i) {
        const auto v = s.v[i];
        if (std::isnan(v.real())) {
          continue;
        }
        const double vm = std::abs(v);
        const auto& b = m_buses_[i]->bus();
        if (vm < rep.vmin) {
          rep.vmin = vm;
          rep.vmin_bus = b.name;
        }
        if (vm > rep.vmax) {
          rep.vmax = vm;
          rep.vmax_bus = b.name;
        }
        const auto breach = [&](double lo, double hi, const std::string& at)
        {
          const double d = std::max(std::isnan(lo) ? 0.0 : lo - vm,
                                    std::isnan(hi) ? 0.0 : vm - hi);
          if (d > 1e-6) {
            ++rep.v_violations;
            if (d > rep.v_violation) {
              rep.v_violation = d;
              rep.v_violation_at = at;
            }
          }
        };
        breach(b.vmin_pu.value_or(nan_v), b.vmax_pu.value_or(nan_v), b.name);
        if (store) {
          m_buses_[i]->set_ac_voltage(scenario, stage, bu, vm);
          m_buses_[i]->set_ac_angle(scenario, stage, bu, std::arg(v));
        }
      }
      for (std::size_t u = 0; u < tpl.units.size(); ++u) {
        const auto& us = tpl.units[u];
        if (bd.unit_on[u] == 0 || (std::isnan(us.vmin) && std::isnan(us.vmax)))
        {
          continue;
        }
        const auto v = s.v[static_cast<std::size_t>(us.bus)];
        if (std::isnan(v.real())) {
          continue;
        }
        const double vm = std::abs(v);
        const double d = std::max(std::isnan(us.vmin) ? 0.0 : us.vmin - vm,
                                  std::isnan(us.vmax) ? 0.0 : vm - us.vmax);
        if (d > 1e-6) {
          ++rep.v_violations;
          if (d > rep.v_violation) {
            rep.v_violation = d;
            rep.v_violation_at = gens[us.gen].generator().name;
          }
        }
      }
      for (std::size_t k = 0; k < tpl.branches.size(); ++k) {
        if (bd.branch_on[k] == 0 || std::isnan(s.isq[k])) {
          continue;
        }
        const auto& br = tpl.branches[k];
        rep.loss_ac += s.loss[k];
        rep.loss_dc += bd.loss_dc[k];
        const double smax =
            std::max(std::abs(s.s_from[k]), std::abs(s.s_to[k]));
        const double qmax =
            std::max(std::abs(s.s_from[k].imag()), std::abs(s.s_to[k].imag()));
        const double rating = bd.rating[k];
        if (rating > 0.0 && smax > rating * (1.0 + 1e-6)) {
          ++rep.overloads;
          rep.fallback_overloads += bd.rating_fallback[k] != 0 ? 1 : 0;
          if (smax / rating > rep.max_loading) {
            rep.max_loading = smax / rating;
            rep.overload_line = lines[br.line].line().name;
          }
          rep.overload_list.push_back({
              .line = lines[br.line].line().name,
              .s_mva = smax,
              .rating = rating,
              .fallback = bd.rating_fallback[k] != 0,
              .p_mw = s.s_from[k].real(),
              .q_mvar = s.s_from[k].imag(),
          });
        }
        // receiving end of the AC flow: books the AC − DC loss (derate)
        const bool fwd = s.s_from[k].real() >= 0.0;
        res.lines[{br.line, scenario.uid(), stage.uid(), bu}] = {
            rating,
            qmax,
            s.s_from[k].real(),
            s.loss[k] - bd.loss_dc[k],
            fwd ? br.to : br.from,
            s.loss[k],
            bd.flow_dc[k],
            m_cfg_.loss_update == AcLossUpdate::loss_factors
                ? loss_factor(br, s, k, bd.loss_dc[k], bd.flow_dc[k])
                : nan_v,
        };
        if (store) {
          const double ika = std::sqrt(s.isq[k])
              / (std::numbers::sqrt3 * (br.vkv > 0.0 ? br.vkv : 1.0));
          lines[br.line].set_ac_result(
              scenario, stage, bu, ika, s.loss[k], smax);
        }
      }
      res.reports.push_back(std::move(rep));
    }
  }

  // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members)
  // a short-lived helper of `ac_check_refine`, never outlives either
  SystemLP& m_system_;
  const AcCheckConfig& m_cfg_;
  // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)
  std::vector<const BusLP*> m_buses_;
  std::map<Uid, int> m_by_uid_;
  std::map<std::string, int> m_by_name_;
  /// `ac_check_lindistflow = system` under `network_model = lindistflow`
  bool m_system_ldf_ {false};
  /// `ac_check_slack_buses`: rank per planning bus (-1: not listed)
  std::vector<int> m_slack_rank_;
  /// the slack bus of each island already logged (bus, reason)
  mutable std::mutex m_slack_log_mtx_;
  mutable std::set<std::pair<int, std::string>> m_slack_logged_;
  /// tie merge: planning bus → AC bus per stage (stage_template)
  mutable std::mutex m_ac_bus_mtx_;
  mutable std::map<StageUid, std::vector<int>> m_ac_bus_;
  std::set<std::string> m_warned_;
  OperatingPoints m_ops_ {};  ///< of the last storing check
  bool m_commit_built_ {false};
  std::map<std::size_t, const CommitmentLP*> m_commit_of_ {};
  std::map<StageUid, std::string> m_network_sha_ {};
  bool m_selection_done_ {false};
  int m_horizon_blocks_ {0};
  std::set<std::tuple<ScenarioUid, StageUid, BlockUid>> m_selected_;
  std::vector<SelectionRow> m_selection_rows_;
  /// warm starts, by bus index (the bus set of a system is fixed):
  /// every block of the last check, and the seed scenario's blocks of
  /// this check; written by the serial reduction only
  std::map<std::tuple<ScenarioUid, StageUid, BlockUid>,
           std::vector<acpf::Complex>>
      m_prev_v_;
  /// Newton iterations per block of the last check (task cost estimate)
  std::map<std::tuple<ScenarioUid, StageUid, BlockUid>, double> m_prev_cost_;
  /// `voltage_rows`: buses that left their band in some check (read-only
  /// while the pool runs, written by the reduction)
  std::set<int> m_vflag_;
  /// `reactive_invest`: the check's own reactive investment columns
  struct DynCap
  {
    int bus {-1};
    StageUid stage {};
    double sign {1.0};
    ColIndex col {};
    std::string name {};
    double annual {0.0};  ///< [$/MVAr-year]
    /// built at least this [MVAr]: the largest support a still
    /// AC-infeasible block needed (`floors`, by block)
    double floor {0.0};
    std::map<std::tuple<ScenarioUid, StageUid, BlockUid>, double> floors {};
  };
  std::vector<DynCap> m_dyn_;
  std::map<std::tuple<int, StageUid, bool>, std::size_t> m_dyn_at_;
  /// banks whose column is linked to the previous stage's
  std::set<std::tuple<int, StageUid, bool>> m_dyn_link_;
  /// zones of `ac_check_calibrate` (built on the first pass)
  std::vector<CalZone> m_cal_;
  std::map<std::pair<StageUid, BlockUid>, std::vector<acpf::Complex>> m_seed_v_;
  ScenarioUid m_seed_scenario_ {};
  /// last: joined (and destroyed) before the members its tasks read
  sparse_lu::Backend m_backend_ {sparse_lu::Backend::builtin};
  sparse_lu::SymbolicCache m_symbolics_ {};  ///< read-only analyses
  LuTally m_lu_ {};
  double m_t_prepare_ {0.0};
  double m_t_pool_ {0.0};
  double m_t_reduce_ {0.0};
  double m_t_blocks_ {0.0};
  int m_pool_tasks_ {0};
  std::unique_ptr<AdaptiveWorkPool> m_pool_;
};

/// Horizon summary of the per-block reports.
struct Horizon
{
  AcCheckStats stats {};
  std::string vmin_at {};
  std::string vmax_at {};
  double max_seconds {0.0};
  std::vector<const BlockReport*> worst;  ///< by max loading, at most 5
  double reactive_step {10.0};  ///< [MVAr] of the capacitor candidates
  AcCandidateModel candidate_model {AcCandidateModel::switched};
  double candidate_cost {0.0};
};

[[nodiscard]] Horizon summarize(const CheckResult& c)
{
  Horizon h;
  auto& s = h.stats;
  s.vmin = inf_v;
  s.vmax = -inf_v;
  std::vector<const BlockReport*> conv;
  for (const auto& r : c.reports) {
    ++s.blocks;
    s.seconds += r.seconds;
    h.max_seconds = std::max(h.max_seconds, r.seconds);
    if (!r.converged) {
      continue;
    }
    ++s.converged;
    conv.push_back(&r);
    const auto where = [&](const std::string& bus)
    {
      return std::format("{} s{} t{} b{}", bus, r.scenario, r.stage, r.block);
    };
    if (r.vmin < s.vmin) {
      s.vmin = r.vmin;
      h.vmin_at = where(r.vmin_bus);
    }
    if (r.vmax > s.vmax) {
      s.vmax = r.vmax;
      h.vmax_at = where(r.vmax_bus);
    }
    s.overload_blocks += r.overloads > 0 ? 1 : 0;
    s.q_limit_blocks += r.q_limited > 0 ? 1 : 0;
    s.voltage_blocks += r.v_violations > 0 ? 1 : 0;
    s.beyond_limit_blocks += r.beyond_limits > 0 ? 1 : 0;
    s.loss_ac_mwh += r.loss_ac * r.duration;
    s.loss_dc_mwh += r.loss_dc * r.duration;
  }
  if (s.converged == 0) {
    s.vmin = 0.0;
    s.vmax = 0.0;
  }
  std::ranges::sort(conv,
                    [](const BlockReport* a, const BlockReport* b)
                    {
                      if (a->max_loading != b->max_loading) {
                        return a->max_loading > b->max_loading;
                      }
                      return a->v_violation > b->v_violation;
                    });
  conv.resize(std::min<std::size_t>(conv.size(), 5));
  h.worst = std::move(conv);
  return h;
}

void write_report(const SystemLP& system,
                  const std::vector<std::tuple<int, double, double>>& its,
                  const CheckResult& last,
                  const Horizon& h)
{
  const auto dir = std::filesystem::path(system.options().output_directory());
  std::error_code ec;
  sandbox_create_directories(dir, ec);
  const auto tag =
      std::format("s{}_p{}", system.scene().uid(), system.phase().uid());
  const auto save = [&](std::string_view stem, const CsvTable& table)
  {
    const auto path = dir / std::format("{}_{}.csv", stem, tag);
    if (auto written = table.write(path); !written) {
      SPDLOG_WARN("AC check: {}", written.error());
    }
  };
  const auto num = [](const auto& v) { return std::format("{}", v); };
  const auto& s = h.stats;
  {
    CsvTable iterations {{
        {.name = "iteration", .kind = CsvKind::number},
        {.name = "obj_value", .kind = CsvKind::number},
        {.name = "max_change_mw", .kind = CsvKind::number},
    }};
    for (const auto& [k, obj, ch] : its) {
      iterations.add_row({
          num(k),
          // Confidential market mode: the objective holds the offer-cost
          // term (solution.csv leaves it empty too).
          confidential_mode_active() ? std::string {}
                                     : std::format("{:.10g}", obj),
          std::format("{:.6g}", ch),
      });
    }
    CsvTable summary {{
        {.name = "blocks", .kind = CsvKind::number},
        {.name = "converged", .kind = CsvKind::number},
        {.name = "vmin", .kind = CsvKind::number},
        {.name = "vmin_at", .kind = CsvKind::text},
        {.name = "vmax", .kind = CsvKind::number},
        {.name = "vmax_at", .kind = CsvKind::text},
        {.name = "overload_blocks", .kind = CsvKind::number},
        {.name = "q_limit_blocks", .kind = CsvKind::number},
        {.name = "voltage_blocks", .kind = CsvKind::number},
        {.name = "beyond_limit_blocks", .kind = CsvKind::number},
        {.name = "loss_ac_mwh", .kind = CsvKind::number},
        {.name = "loss_dc_mwh", .kind = CsvKind::number},
        {.name = "seconds", .kind = CsvKind::number},
        {.name = "max_block_seconds", .kind = CsvKind::number},
    }};
    summary.add_row({
        num(s.blocks),
        num(s.converged),
        std::format("{:.6f}", s.vmin),
        std::string {h.vmin_at},
        std::format("{:.6f}", s.vmax),
        std::string {h.vmax_at},
        num(s.overload_blocks),
        num(s.q_limit_blocks),
        num(s.voltage_blocks),
        num(s.beyond_limit_blocks),
        std::format("{:.6f}", s.loss_ac_mwh),
        std::format("{:.6f}", s.loss_dc_mwh),
        std::format("{:.4f}", s.seconds),
        std::format("{:.6f}", h.max_seconds),
    });
    // two tables in one file, an empty line between them (historical
    // layout); each one written by Arrow
    const auto path = dir / std::format("ac_check_{}.csv", tag);
    if (auto written = write_csv_sections(path, {&iterations, &summary});
        !written)
    {
      SPDLOG_WARN("AC check: {}", written.error());
    }
  }
  {
    CsvTable blocks {{
        {.name = "scenario", .kind = CsvKind::number},
        {.name = "stage", .kind = CsvKind::number},
        {.name = "block", .kind = CsvKind::number},
        {.name = "converged", .kind = CsvKind::number},
        {.name = "iterations", .kind = CsvKind::number},
        {.name = "islands", .kind = CsvKind::number},
        {.name = "shunt_rounds", .kind = CsvKind::number},
        {.name = "vmin", .kind = CsvKind::number},
        {.name = "vmin_bus", .kind = CsvKind::text},
        {.name = "vmax", .kind = CsvKind::number},
        {.name = "vmax_bus", .kind = CsvKind::text},
        {.name = "v_violations", .kind = CsvKind::number},
        {.name = "v_violation", .kind = CsvKind::number},
        {.name = "v_violation_at", .kind = CsvKind::text},
        {.name = "loss_ac_mw", .kind = CsvKind::number},
        {.name = "loss_dc_mw", .kind = CsvKind::number},
        {.name = "overloads", .kind = CsvKind::number},
        {.name = "fallback_overloads", .kind = CsvKind::number},
        {.name = "max_loading", .kind = CsvKind::number},
        {.name = "overload_line", .kind = CsvKind::text},
        {.name = "slack_mw", .kind = CsvKind::number},
        {.name = "slack_mvar", .kind = CsvKind::number},
        {.name = "q_limited", .kind = CsvKind::number},
        {.name = "units_beyond_limits", .kind = CsvKind::number},
        {.name = "seconds", .kind = CsvKind::number},
        {.name = "mismatch", .kind = CsvKind::number},
        {.name = "mismatch_bus", .kind = CsvKind::text},
    }};
    const auto f6 = [](double v) { return std::format("{:.6f}", v); };
    for (const auto& r : last.reports) {
      blocks.add_row({
          num(r.scenario),
          num(r.stage),
          num(r.block),
          r.converged ? "1" : "0",
          num(r.iterations),
          num(r.islands),
          num(r.shunt_rounds),
          f6(std::isfinite(r.vmin) ? r.vmin : 0.0),
          num(r.vmin_bus),
          f6(r.converged ? r.vmax : 0.0),
          num(r.vmax_bus),
          num(r.v_violations),
          f6(r.v_violation),
          num(r.v_violation_at),
          f6(r.loss_ac),
          f6(r.loss_dc),
          num(r.overloads),
          num(r.fallback_overloads),
          std::format("{:.4f}", r.max_loading),
          num(r.overload_line),
          f6(r.slack_mw),
          f6(r.slack_mvar),
          num(r.q_limited),
          num(r.beyond_limits),
          f6(r.seconds),
          f6(r.mismatch),
          num(r.mismatch_bus),
      });
    }
    save("ac_check_blocks", blocks);
  }
  bool any_line = false;
  bool any_unit = false;
  for (const auto& r : last.reports) {
    any_line = any_line || !r.overload_list.empty();
    any_unit = any_unit || !r.shares.empty() || !r.q_hits.empty();
  }
  if (any_line) {
    CsvTable lines {{
        {.name = "scenario", .kind = CsvKind::number},
        {.name = "stage", .kind = CsvKind::number},
        {.name = "block", .kind = CsvKind::number},
        {.name = "line", .kind = CsvKind::text},
        {.name = "s_mva", .kind = CsvKind::number},
        {.name = "rating_mva", .kind = CsvKind::number},
        {.name = "loading", .kind = CsvKind::number},
        {.name = "rating_from_tmax", .kind = CsvKind::number},
        {.name = "p_mw", .kind = CsvKind::number},
        {.name = "q_mvar", .kind = CsvKind::number},
    }};
    for (const auto& r : last.reports) {
      for (const auto& o : r.overload_list) {
        lines.add_row({
            num(r.scenario),
            num(r.stage),
            num(r.block),
            num(o.line),
            std::format("{:.6f}", o.s_mva),
            std::format("{:.6f}", o.rating),
            std::format("{:.6f}", o.s_mva / o.rating),
            o.fallback ? "1" : "0",
            std::format("{:.6f}", o.p_mw),
            std::format("{:.6f}", o.q_mvar),
        });
      }
    }
    save("ac_check_lines", lines);
  }
  // reactive candidates of the AC-infeasible / out-of-band blocks
  // (option): per bus the largest capacitor and reactor need
  std::map<std::string, double> cap_mvar;
  std::map<std::string, double> reac_mvar;
  std::set<std::string> cap_fixed;
  bool any_reactive = false;
  for (const auto& r : last.reports) {
    cap_fixed.insert(r.reactive_fixed.begin(), r.reactive_fixed.end());
    for (const auto& [bus, mvar] : r.reactive) {
      any_reactive = true;
      auto& m = mvar > 0.0 ? cap_mvar[bus] : reac_mvar[bus];
      m = std::max(m, std::abs(mvar));
    }
  }
  if (any_reactive) {
    CsvTable reactive {{
        {.name = "scenario", .kind = CsvKind::number},
        {.name = "stage", .kind = CsvKind::number},
        {.name = "block", .kind = CsvKind::number},
        {.name = "bus", .kind = CsvKind::text},
        {.name = "mvar", .kind = CsvKind::number},
        {.name = "feasible", .kind = CsvKind::number},
    }};
    for (const auto& r : last.reports) {
      for (const auto& [bus, mvar] : r.reactive) {
        reactive.add_row({
            num(r.scenario),
            num(r.stage),
            num(r.block),
            bus,
            std::format("{:.3f}", mvar),
            r.reactive_ok ? "1" : "0",
        });
      }
    }
    save("ac_check_reactive", reactive);
    // the same as Capacitor elements to merge into the next run
    const auto path = dir / std::format("ac_check_capacitors_{}.json", tag);
    // Built in memory and committed atomically through the path sandbox
    // (a plain std::ofstream, unchecked, outside the
    // sandbox).
    std::ostringstream f;
    {
      f << "{\n  \"system\": {\n    \"capacitor_array\": [";
      int uid = 90001;
      const char* sep = "\n";
      const auto model = h.candidate_model;
      const auto emit = [&](const std::string& bus, double mvar, bool reactor)
      {
        // a bank at a voltage-regulated bus stays in service (fixed);
        // the others per `ac_check_reactive_candidate_model`
        const bool fixed =
            cap_fixed.contains(bus) || model == AcCandidateModel::fixed;
        const double sign = reactor ? -1.0 : 1.0;
        std::string size;
        if (h.candidate_cost > 0.0) {
          // an expansion candidate of up to the sized MVAr
          size = std::format(R"("capacity": 0, "expcap": {:.3f}, "expmod": 1, )"
                             R"("annual_capcost": {})",
                             mvar,
                             h.candidate_cost);
        } else {
          size = std::format(R"("capacity": {:.3f})", mvar);
        }
        std::string kind;
        if (fixed) {
          kind = std::format(R"("q_step": {:.3f}, "switched": false)",
                             sign * mvar);
        } else if (model == AcCandidateModel::stepped) {
          kind = std::format(
              R"("q_step": {:.3f}, "switched": true, "integer_steps": true, )"
              R"("vmin_pu": 0.95, "vmax_pu": 1.05)",
              sign * std::min(mvar, h.reactive_step));
        } else {
          kind = std::format(
              R"("q_step": {:.3f}, "switched": true, "integer_steps": false, )"
              R"("vmin_pu": 0.95, "vmax_pu": 1.05)",
              sign * std::min(mvar, h.reactive_step));
        }
        f << std::format(
            "{}      {{\"uid\": {}, \"name\": \"ac_{}_{}\", \"bus\": "
            "\"{}\", {}, {}}}",
            sep,
            uid++,
            reactor ? "r" : "q",
            bus,
            bus,
            size,
            kind);
        sep = ",\n";
      };
      for (const auto& [bus, mvar] : cap_mvar) {
        emit(bus, mvar, false);
      }
      for (const auto& [bus, mvar] : reac_mvar) {
        emit(bus, mvar, true);
      }
      f << "\n    ]\n  }\n}\n";
    }
    if (auto w = fio::write_atomic(path, f.view(), fio::FileClass::bulk); w) {
      SPDLOG_INFO(
          "AC check: {} reactive candidate(s), {:.1f} MVAr capacitive and "
          "{:.1f} MVAr inductive in total, written to '{}' (merge it into "
          "the next run)",
          cap_mvar.size() + reac_mvar.size(),
          std::ranges::fold_left(
              cap_mvar | std::views::values, 0.0, std::plus {}),
          std::ranges::fold_left(
              reac_mvar | std::views::values, 0.0, std::plus {}),
          path.string());
    } else {
      SPDLOG_WARN("AC check: {}", w.error().message());
      record_output_write_failure(path.string(), w.error().message());
    }
  }
  // Q of the shunt banks per block
  if (std::ranges::any_of(
          last.reports, [](const BlockReport& r) { return !r.shunts.empty(); }))
  {
    CsvTable shunts {{
        {.name = "scenario", .kind = CsvKind::number},
        {.name = "stage", .kind = CsvKind::number},
        {.name = "block", .kind = CsvKind::number},
        {.name = "capacitor", .kind = CsvKind::text},
        {.name = "bus", .kind = CsvKind::text},
        {.name = "dispatch", .kind = CsvKind::text},
        {.name = "q_mvar", .kind = CsvKind::number},
        {.name = "qmax_mvar", .kind = CsvKind::number},
    }};
    for (const auto& r : last.reports) {
      for (const auto& sh : r.shunts) {
        shunts.add_row({
            num(r.scenario),
            num(r.stage),
            num(r.block),
            num(sh.cap),
            num(sh.bus),
            sh.continuous ? "continuous" : "steps",
            std::format("{:.3f}", sh.q_mvar),
            std::format("{:.3f}", sh.qmax_mvar),
        });
      }
    }
    save("ac_check_shunts", shunts);
  }
  if (any_unit) {
    CsvTable units {{
        {.name = "scenario", .kind = CsvKind::number},
        {.name = "stage", .kind = CsvKind::number},
        {.name = "block", .kind = CsvKind::number},
        {.name = "unit", .kind = CsvKind::text},
        {.name = "bus", .kind = CsvKind::text},
        {.name = "kind", .kind = CsvKind::text},
        {.name = "value", .kind = CsvKind::number},
        {.name = "flag", .kind = CsvKind::text},
    }};
    for (const auto& r : last.reports) {
      for (const auto& u : r.shares) {
        units.add_row({
            num(r.scenario),
            num(r.stage),
            num(r.block),
            num(u.unit),
            "",
            "slack_mw",
            std::format("{:.6f}", u.mw),
            u.beyond ? "beyond_pmin_pmax" : "",
        });
      }
      for (const auto& q : r.q_hits) {
        std::string_view kind = "slack_below_qmin";
        switch (q.side) {
          case 1:
            kind = "qmax";
            break;
          case -1:
            kind = "qmin";
            break;
          case 2:
            kind = "slack_above_qmax";
            break;
          default:
            break;
        }
        units.add_row({
            num(r.scenario),
            num(r.stage),
            num(r.block),
            num(q.unit),
            num(q.bus),
            "q_mvar",
            std::format("{:.6f}", q.q),
            std::string {kind},
        });
      }
    }
    save("ac_check_units", units);
  }
}

/// `ac_check_calibration_s*_p*.{parquet,csv}`: one row per calibration
/// change.  It can reach millions of rows (passes x zones x blocks x
/// buses with `ac_check_blocks = all`), so it follows `output_format` /
/// `output_compression` through the element-output writer.
#if GTOPT_USE_ARROW
[[nodiscard]] arrow::Result<std::shared_ptr<arrow::Table>> calibration_table(
    const std::vector<AcChecker::CalRecord>& records)
{
  arrow::Int32Builder pass;
  arrow::StringBuilder zone;
  arrow::StringBuilder quantity;
  arrow::Int32Builder scenario;
  arrow::Int32Builder stage;
  arrow::Int32Builder block;
  arrow::StringBuilder bus;
  arrow::DoubleBuilder before;
  arrow::DoubleBuilder after;
  arrow::DoubleBuilder deficit;
  for (const auto& r : records) {
    ARROW_RETURN_NOT_OK(pass.Append(r.pass));
    ARROW_RETURN_NOT_OK(zone.Append(r.zone));
    ARROW_RETURN_NOT_OK(quantity.Append(r.quantity));
    ARROW_RETURN_NOT_OK(scenario.Append(r.scenario.value()));
    ARROW_RETURN_NOT_OK(stage.Append(r.stage.value()));
    ARROW_RETURN_NOT_OK(block.Append(r.block.value()));
    ARROW_RETURN_NOT_OK(bus.Append(r.bus));
    ARROW_RETURN_NOT_OK(before.Append(r.before));
    ARROW_RETURN_NOT_OK(after.Append(r.after));
    ARROW_RETURN_NOT_OK(deficit.Append(r.deficit));
  }
  std::vector<std::shared_ptr<arrow::Array>> arrays(10);
  ARROW_RETURN_NOT_OK(pass.Finish(arrays.data()));
  ARROW_RETURN_NOT_OK(zone.Finish(&arrays[1]));
  ARROW_RETURN_NOT_OK(quantity.Finish(&arrays[2]));
  ARROW_RETURN_NOT_OK(scenario.Finish(&arrays[3]));
  ARROW_RETURN_NOT_OK(stage.Finish(&arrays[4]));
  ARROW_RETURN_NOT_OK(block.Finish(&arrays[5]));
  ARROW_RETURN_NOT_OK(bus.Finish(&arrays[6]));
  ARROW_RETURN_NOT_OK(before.Finish(&arrays[7]));
  ARROW_RETURN_NOT_OK(after.Finish(&arrays[8]));
  ARROW_RETURN_NOT_OK(deficit.Finish(&arrays[9]));
  const auto schema = arrow::schema({
      arrow::field("pass", arrow::int32()),
      arrow::field("zone", arrow::utf8()),
      arrow::field("quantity", arrow::utf8()),
      arrow::field("scenario", arrow::int32()),
      arrow::field("stage", arrow::int32()),
      arrow::field("block", arrow::int32()),
      arrow::field("bus", arrow::utf8()),
      arrow::field("before", arrow::float64()),
      arrow::field("after", arrow::float64()),
      arrow::field("deficit", arrow::float64()),
  });
  return arrow::Table::Make(schema, arrays);
}
#else
[[nodiscard]] ArrowTable calibration_table(
    const std::vector<AcChecker::CalRecord>& records)
{
  Int32Builder pass;
  StringBuilder zone;
  StringBuilder quantity;
  Int32Builder scenario;
  Int32Builder stage;
  Int32Builder block;
  StringBuilder bus;
  DoubleBuilder before;
  DoubleBuilder after;
  DoubleBuilder deficit;
  for (const auto& r : records) {
    pass.append(r.pass);
    zone.append(r.zone);
    quantity.append(r.quantity);
    scenario.append(r.scenario.value());
    stage.append(r.stage.value());
    block.append(r.block.value());
    bus.append(r.bus);
    before.append(r.before);
    after.append(r.after);
    deficit.append(r.deficit);
  }
  return make_table({{.name = "pass", .type = ColumnType::int32},
                     {.name = "zone", .type = ColumnType::string},
                     {.name = "quantity", .type = ColumnType::string},
                     {.name = "scenario", .type = ColumnType::int32},
                     {.name = "stage", .type = ColumnType::int32},
                     {.name = "block", .type = ColumnType::int32},
                     {.name = "bus", .type = ColumnType::string},
                     {.name = "before", .type = ColumnType::float64},
                     {.name = "after", .type = ColumnType::float64},
                     {.name = "deficit", .type = ColumnType::float64}},
                    {pass.finish(),
                     zone.finish(),
                     quantity.finish(),
                     scenario.finish(),
                     stage.finish(),
                     block.finish(),
                     bus.finish(),
                     before.finish(),
                     after.finish(),
                     deficit.finish()});
}
#endif

void write_calibration(const SystemLP& system,
                       const std::vector<AcChecker::CalRecord>& records)
{
  const auto& options = system.options();
  const auto dir = std::filesystem::path(options.output_directory());
  std::error_code ec;
  sandbox_create_directories(dir, ec);
  const auto stem = dir
      / std::format("ac_check_calibration_s{}_p{}",
                    system.scene().uid(),
                    system.phase().uid());
  const auto table = calibration_table(records);
#if GTOPT_USE_ARROW
  const auto status = table.ok()
      ? write_output_table(
            options.output_format(), stem, *table, options.output_compression())
      : table.status();
  if (!status.ok()) {
    SPDLOG_WARN(
        "AC check: cannot write '{}': {}", stem.string(), status.ToString());
  }
#else
  if (!table) {
    SPDLOG_WARN("AC check: cannot write '{}': calibration table failed",
                stem.string());
    return;
  }
  const auto status = write_output_table(
      options.output_format(), stem, table, options.output_compression());
  if (!status.has_value()) {
    SPDLOG_WARN(
        "AC check: cannot write '{}': {}", stem.string(), status.error());
  }
#endif
}

/// Column builders of one operating-point table.
#if GTOPT_USE_ARROW
class OpTableBuilder
{
public:
  void key(const OperatingPoints::Key3& k, Uid uid)
  {
    (void)m_scenario_.Append(k.scenario);
    (void)m_stage_.Append(k.stage);
    (void)m_block_.Append(k.block);
    (void)m_uid_.Append(static_cast<std::int32_t>(uid));
  }
  void num(std::size_t col, double v) { (void)slot(m_nums_, col).Append(v); }
  void flag(std::size_t col, std::int32_t v)
  {
    (void)slot(m_ints_, col).Append(v);
  }
  void str(std::string_view v) { (void)m_text_.Append(v); }

  /// key columns, then the int, number and text columns by name
  [[nodiscard]] arrow::Result<std::shared_ptr<arrow::Table>> finish(
      std::string_view uid_name,
      const std::vector<std::string>& int_names,
      const std::vector<std::string>& num_names,
      std::string_view text_name = {})
  {
    for (std::size_t c = 0; c < int_names.size(); ++c) {
      (void)slot(m_ints_, c);
    }
    for (std::size_t c = 0; c < num_names.size(); ++c) {
      (void)slot(m_nums_, c);
    }
    arrow::FieldVector fields {
        arrow::field("scenario", arrow::int32()),
        arrow::field("stage", arrow::int32()),
        arrow::field("block", arrow::int32()),
    };
    std::vector<std::shared_ptr<arrow::Array>> arrays(3);
    ARROW_RETURN_NOT_OK(m_scenario_.Finish(arrays.data()));
    ARROW_RETURN_NOT_OK(m_stage_.Finish(&arrays[1]));
    ARROW_RETURN_NOT_OK(m_block_.Finish(&arrays[2]));
    if (!uid_name.empty()) {
      fields.push_back(arrow::field(std::string {uid_name}, arrow::int32()));
      arrays.emplace_back();
      ARROW_RETURN_NOT_OK(m_uid_.Finish(&arrays.back()));
    }
    for (std::size_t c = 0; c < int_names.size(); ++c) {
      fields.push_back(arrow::field(int_names[c], arrow::int32()));
      arrays.emplace_back();
      ARROW_RETURN_NOT_OK(m_ints_[c]->Finish(&arrays.back()));
    }
    for (std::size_t c = 0; c < num_names.size(); ++c) {
      fields.push_back(arrow::field(num_names[c], arrow::float64()));
      arrays.emplace_back();
      ARROW_RETURN_NOT_OK(m_nums_[c]->Finish(&arrays.back()));
    }
    if (!text_name.empty()) {
      fields.push_back(arrow::field(std::string {text_name}, arrow::utf8()));
      arrays.emplace_back();
      ARROW_RETURN_NOT_OK(m_text_.Finish(&arrays.back()));
    }
    return arrow::Table::Make(arrow::schema(fields), arrays);
  }

private:
  /// column @p col of @p cols, created on first use (builders are not
  /// movable)
  template<typename B>
  static B& slot(std::vector<std::unique_ptr<B>>& cols, std::size_t col)
  {
    while (cols.size() <= col) {
      cols.push_back(std::make_unique<B>());
    }
    return *cols[col];
  }

  arrow::Int32Builder m_scenario_;
  arrow::Int32Builder m_stage_;
  arrow::Int32Builder m_block_;
  arrow::Int32Builder m_uid_;
  std::vector<std::unique_ptr<arrow::Int32Builder>> m_ints_;
  std::vector<std::unique_ptr<arrow::DoubleBuilder>> m_nums_;
  arrow::StringBuilder m_text_;
};
#else
class OpTableBuilder
{
public:
  void key(const OperatingPoints::Key3& k, Uid uid)
  {
    m_scenario_.append(k.scenario);
    m_stage_.append(k.stage);
    m_block_.append(k.block);
    m_uid_.append(static_cast<std::int32_t>(uid));
  }
  void num(std::size_t col, double v) { slot(m_nums_, col).append(v); }
  void flag(std::size_t col, std::int32_t v) { slot(m_ints_, col).append(v); }
  void str(std::string_view v) { m_text_.append(v); }

  /// key columns, then the int, number and text columns by name
  [[nodiscard]] ArrowTable finish(std::string_view uid_name,
                                  const std::vector<std::string>& int_names,
                                  const std::vector<std::string>& num_names,
                                  std::string_view text_name = {})
  {
    for (std::size_t c = 0; c < int_names.size(); ++c) {
      (void)slot(m_ints_, c);
    }
    for (std::size_t c = 0; c < num_names.size(); ++c) {
      (void)slot(m_nums_, c);
    }
    std::vector<Field> fields {
        {.name = "scenario", .type = ColumnType::int32},
        {.name = "stage", .type = ColumnType::int32},
        {.name = "block", .type = ColumnType::int32},
    };
    std::vector<std::shared_ptr<ColumnArray>> arrays;
    arrays.push_back(m_scenario_.finish());
    arrays.push_back(m_stage_.finish());
    arrays.push_back(m_block_.finish());
    if (!uid_name.empty()) {
      fields.push_back(
          {.name = std::string {uid_name}, .type = ColumnType::int32});
      arrays.push_back(m_uid_.finish());
    }
    for (std::size_t c = 0; c < int_names.size(); ++c) {
      fields.push_back({.name = int_names[c], .type = ColumnType::int32});
      arrays.push_back(m_ints_[c]->finish());
    }
    for (std::size_t c = 0; c < num_names.size(); ++c) {
      fields.push_back({.name = num_names[c], .type = ColumnType::float64});
      arrays.push_back(m_nums_[c]->finish());
    }
    if (!text_name.empty()) {
      fields.push_back(
          {.name = std::string {text_name}, .type = ColumnType::string});
      arrays.push_back(m_text_.finish());
    }
    return make_table(std::move(fields), std::move(arrays));
  }

private:
  template<typename B>
  static B& slot(std::vector<std::unique_ptr<B>>& cols, std::size_t col)
  {
    while (cols.size() <= col) {
      cols.push_back(std::make_unique<B>());
    }
    return *cols[col];
  }

  Int32Builder m_scenario_;
  Int32Builder m_stage_;
  Int32Builder m_block_;
  Int32Builder m_uid_;
  std::vector<std::unique_ptr<Int32Builder>> m_ints_;
  std::vector<std::unique_ptr<DoubleBuilder>> m_nums_;
  StringBuilder m_text_;
};
#endif

/// `ac_check_op_<class>_s*_p*` (`output_format`): the operating points
/// of `ac_check_emit_operating_points` — units: V [p.u.], angle [rad],
/// P [MW], Q [MVAr], shunts [MVAr at 1 p.u.], shift [deg], f_base [Hz].
void write_operating_points(const SystemLP& system, const OperatingPoints& op)
{
  const auto& options = system.options();
  const auto dir = std::filesystem::path(options.output_directory());
  std::error_code ec;
  sandbox_create_directories(dir, ec);
  const auto write = [&](std::string_view cls,
#if GTOPT_USE_ARROW
                         arrow::Result<std::shared_ptr<arrow::Table>> table)
#else
                         const ArrowTable& table)
#endif
  {
    const auto stem = dir
        / std::format("ac_check_op_{}_s{}_p{}",
                      cls,
                      system.scene().uid(),
                      system.phase().uid());
#if GTOPT_USE_ARROW
    const auto status = table.ok()
        ? write_output_table(options.output_format(),
                             stem,
                             *table,
                             options.output_compression())
        : table.status();
    if (!status.ok()) {
      SPDLOG_WARN(
          "AC check: cannot write '{}': {}", stem.string(), status.ToString());
    }
#else
    const auto status = write_output_table(
        options.output_format(), stem, table, options.output_compression());
    if (!status.has_value()) {
      SPDLOG_WARN(
          "AC check: cannot write '{}': {}", stem.string(), status.error());
    }
#endif
  };
  {
    OpTableBuilder t;
    for (const auto& r : op.meta) {
      t.key(r.k, Uid {0});
      t.flag(0, r.converged ? 1 : 0);
      t.num(0, r.f_base);
      t.str(r.network);
    }
    write("meta", t.finish({}, {"converged"}, {"f_base"}, "network"));
  }
  {
    OpTableBuilder t;
    for (const auto& r : op.bus) {
      t.key(r.k, r.uid);
      t.flag(0, r.slack ? 1 : 0);
      t.num(0, r.vm);
      t.num(1, r.va);
      t.num(2, r.b_mvar);
    }
    write("bus", t.finish("uid", {"slack"}, {"vm", "va", "b_shunt"}));
  }
  {
    OpTableBuilder t;
    for (const auto& r : op.generator) {
      t.key(r.k, r.uid);
      t.flag(0, r.status);
      t.num(0, r.p);
      t.num(1, r.q);
      t.num(2, r.vset);
    }
    write("generator", t.finish("uid", {"status"}, {"p", "q", "vset"}));
  }
  {
    OpTableBuilder t;
    for (const auto& r : op.demand) {
      t.key(r.k, r.uid);
      t.num(0, r.p);
      t.num(1, r.q);
    }
    write("demand", t.finish("uid", {}, {"p", "q"}));
  }
  {
    OpTableBuilder t;
    for (const auto& r : op.line) {
      t.key(r.k, r.uid);
      t.flag(0, r.in_service ? 1 : 0);
      t.num(0, r.tap);
      t.num(1, r.shift_deg);
      t.num(2, r.p_lp);
      t.num(3, r.p_ac);
      t.num(4, r.q_ac);
    }
    write("line",
          t.finish("uid",
                   {"in_service"},
                   {"tap", "shift_deg", "p_lp", "p_ac", "q_ac"}));
  }
  {
    OpTableBuilder t;
    for (const auto& r : op.capacitor) {
      t.key(r.k, r.uid);
      t.flag(0, r.steps);
      t.num(0, r.q_mvar);
    }
    write("capacitor", t.finish("uid", {"steps"}, {"q"}));
  }
  {
    OpTableBuilder t;
    for (const auto& r : op.dclink) {
      t.key(r.k, r.uid);
      t.flag(0, static_cast<std::int32_t>(r.bus_a));
      t.flag(1, static_cast<std::int32_t>(r.bus_b));
      t.num(0, r.p_a);
      t.num(1, r.p_b);
    }
    write("dclink", t.finish("uid", {"bus_a", "bus_b"}, {"p_a", "p_b"}));
  }
}

/// `ac_check_selected_blocks_s*_p*.csv`: the blocks of `selected` and
/// the selector (rank, metric) that picked each.
void write_selection(const SystemLP& system,
                     const std::vector<SelectionRow>& rows)
{
  const auto dir = std::filesystem::path(system.options().output_directory());
  std::error_code ec;
  sandbox_create_directories(dir, ec);
  const auto path = dir
      / std::format("ac_check_selected_blocks_s{}_p{}.csv",
                    system.scene().uid(),
                    system.phase().uid());
  CsvTable table {{
      {.name = "scenario", .kind = CsvKind::number},
      {.name = "stage", .kind = CsvKind::number},
      {.name = "block", .kind = CsvKind::number},
      {.name = "selector", .kind = CsvKind::text},
      {.name = "rank", .kind = CsvKind::number},
      {.name = "value", .kind = CsvKind::number},
  }};
  for (const auto& r : rows) {
    table.add_row({
        std::format("{}", r.su),
        std::format("{}", r.tu),
        std::format("{}", r.bu),
        std::format("{}", r.selector),
        std::format("{}", r.rank),
        std::format("{:.10g}", r.value),
    });
  }
  if (auto written = table.write(path); !written) {
    SPDLOG_WARN("AC check: {}", written.error());
  }
}

}  // namespace

std::expected<AcCheckStats, Error> ac_check_refine(
    SystemLP& system, const SolverOptions& solver_options)
{
  const auto& opts = system.options();
  AcCheckConfig cfg;
  try {
    cfg = AcCheckConfig::from(opts.model_options());
  } catch (const std::invalid_argument& e) {
    return std::unexpected(Error {
        .code = ErrorCode::InvalidInput,
        .message = e.what(),
    });
  }
  if (cfg.mode == AcCheckMode::off) {
    return AcCheckStats {};
  }
  if (opts.use_lindistflow()) {
    if (cfg.lindistflow == AcCheckLindistflow::skip) {
      SPDLOG_WARN(
          "AC check: ac_check is for the DC network model; LinDistFlow has "
          "ldf_ac_check, ac_check_lindistflow = system checks the whole "
          "network (skipped)");
      return AcCheckStats {};
    }
    // the whole-system check reads the LP's balances; it validates, it
    // does not re-solve
    if (cfg.mode == AcCheckMode::derate) {
      SPDLOG_WARN(
          "AC check: ac_check = derate is for the DC network model; "
          "ac_check_lindistflow = system runs it as report");
      cfg.mode = AcCheckMode::report;
    }
    if (cfg.calibrate_voltage || cfg.calibrate_strength) {
      SPDLOG_WARN(
          "AC check: ac_check_calibrate is for the DC network model "
          "(ignored with ac_check_lindistflow = system)");
      cfg.calibrate_voltage = false;
      cfg.calibrate_strength = false;
    }
    if (lower(opts.model_options().ldf_ac_check.value_or(
            DefaultRef<std::string> {"model", "ldf-ac-check"}))
        == "slp")
    {
      SPDLOG_WARN(
          "AC check: ldf_ac_check = slp books its AC loss corrections in the "
          "balance rows; the whole-system check reads them as bus loads "
          "(use ldf_ac_check = report or off with ac_check_lindistflow = "
          "system)");
    }
  }
  if (opts.use_single_bus()) {
    SPDLOG_WARN("AC check: single-bus model, no network to check (skipped)");
    return AcCheckStats {};
  }
  system.rebuild_collections_if_needed();
  AcChecker checker(system, cfg);
  auto& li = system.linear_interface();
  const auto t0 = std::chrono::steady_clock::now();

  std::vector<std::tuple<int, double, double>> history;
  DerateState state;
  AcCheckStats stats;
  const auto count = [&](const CheckResult& r)
  {
    stats.nr_iterations = gtopt::add_sat(stats.nr_iterations, r.nr_iterations);
    stats.warm_starts += r.warm_starts;
    stats.warm_fallbacks += r.fallbacks;
    stats.dc_starts += r.dc_starts;
    stats.dc_fallbacks += r.dc_fallbacks;
    stats.low_voltage_rejects += r.low_voltage;
    ++stats.checks;
  };
  const auto converged_of = [](const CheckResult& r)
  {
    return static_cast<int>(
        std::ranges::count_if(r.reports, &BlockReport::converged));
  };
  // `reactive_invest`: an AC-infeasible block still asks for support (its
  // candidates become floors at the next iteration): not converged
  const auto all_feasible = [&](const CheckResult& r)
  {
    return !(cfg.voltage_rows && cfg.reactive_invest)
        || converged_of(r) == static_cast<int>(r.reports.size());
  };
  // `ac_check_reoptimize_investment`: before a derate re-solve, release
  // the plan the post-MIP polish fixed (`unfix_mip`) so the MIP
  // re-optimizes the investment, warm-started from the incumbent; the
  // polish in `SystemLP::resolve` fixes it again for the duals.  Not with
  // the `freeze` strategy, whose point is a fixed investment.
  const bool reopt = cfg.mode == AcCheckMode::derate
      && cfg.reoptimize_investment && cfg.strategy != AcDerateStrategy::freeze;
  if (cfg.reoptimize_investment && !reopt
      && cfg.strategy == AcDerateStrategy::freeze)
  {
    SPDLOG_WARN(
        "AC check: ac_check_reoptimize_investment ignored with "
        "ac_check_derate_strategy = freeze");
  }
  if (cfg.mode == AcCheckMode::derate && !reopt && li.mip_fixed()) {
    SPDLOG_WARN(
        "AC check derate: the integer decisions (commitment, builds) stay "
        "fixed at the first MIP solution, so the derated plan is optimal "
        "for them only; ac_check_reoptimize_investment = true re-solves the "
        "MIP");
  }
  const auto resolve_lp = [&]
  {
    if (reopt && stats.mip_resolves < cfg.max_mip_resolves && li.mip_fixed()) {
      const auto x0 = li.get_col_sol_raw();
      const std::vector<double> x(x0.begin(), x0.end());
      if (li.unfix_mip() > 0) {
        ++stats.mip_resolves;
        std::ignore = li.set_mip_start(x, MipStartEffort::repair);
      }
    }
    return system.resolve(solver_options);
  };
  // back to the state `last` of the previous iteration; a rollback never
  // fails while the original LP solves: without its voltage rows, then
  // with the original bounds, if the restored LP is not optimal
  // the derate re-solve with the plan fixed (a rollback or a halved
  // step restores the operation, not a new investment)
  const auto resolve_fixed = [&] { return system.resolve(solver_options); };
  const auto roll_back =
      [&](const DerateState& last,
          const std::vector<std::pair<ColIndex, double>>& plan)
      -> std::expected<void, Error>
  {
    // the integer columns the polish fixed at the failed plan are freed;
    // the capacities of `plan` then decide them
    if (li.mip_fixed()) {
      std::ignore = li.unfix_mip();
    }
    checker.fix_plan(plan);
    checker.release_voltage_rows(last, state);
    {
      // the deficit / overshoot columns stay in the LP, and the bases of
      // every bound / coefficient the derate touched since `last` are
      // kept, so `derate_apply` resets what `last` does not set
      auto vslack = std::move(state.vslack);
      auto vexcess = std::move(state.vexcess);
      auto col_base = std::move(state.col_base);
      auto row_base = std::move(state.row_base);
      auto coef_base = std::move(state.coef_base);
      const auto shifted = std::move(state.row_shift);
      state = last;
      state.vslack = std::move(vslack);
      state.vexcess = std::move(vexcess);
      state.col_base = std::move(col_base);
      state.row_base = std::move(row_base);
      state.coef_base = std::move(coef_base);
      for (const auto& [row, d] : shifted) {
        state.row_shift.try_emplace(row, 0.0);
      }
    }
    checker.derate_apply(state);
    if (auto back = resolve_fixed(); back && *back == 0) {
      return {};
    }
    SPDLOG_WARN(
        "AC check derate: the rolled-back LP is not optimal; voltage rows "
        "released");
    checker.release_all_voltage_rows(state);
    if (auto back = resolve_fixed(); back && *back == 0) {
      return {};
    }
    SPDLOG_WARN(
        "AC check derate: still not optimal; the original bounds restored");
    checker.derate_reset(state);
    auto back = resolve_fixed();
    if (!back) {
      return std::unexpected(std::move(back.error()));
    }
    if (*back != 0) {
      return std::unexpected(Error {
          .code = ErrorCode::SolverError,
          .message = std::format(
              "AC check derate: the LP with its original bounds is not "
              "optimal (status {})",
              *back),
      });
    }
    return {};
  };
  auto pt = checker.check(nullptr, /*store=*/true);
  count(pt);
  history.emplace_back(0, li.get_obj_value(), 0.0);
  if (cfg.calibrate_voltage || cfg.calibrate_strength) {
    // Monotone calibration of the reactive / fault-level reserve: the
    // requirements only rise, so the passes stop when none does.
    std::vector<AcChecker::CalRecord> records;
    for (int pass = 1; pass <= std::max(cfg.iterations, 1); ++pass) {
      const int changes = checker.calibrate(pass, records);
      if (changes == 0) {
        stats.calibration_converged = true;
        break;
      }
      stats.calibration_raises += changes;
      const auto t_lp = std::chrono::steady_clock::now();
      // a raised requirement may need more investment: the integer
      // columns the post-MIP polish fixed are released (the previous
      // plan is the MIP start), so a MIP re-optimizes its plan
      if (li.mip_fixed()) {
        const auto x0 = li.get_col_sol_raw();
        const std::vector<double> x(x0.begin(), x0.end());
        if (li.unfix_mip() > 0) {
          std::ignore = li.set_mip_start(x, MipStartEffort::repair);
        }
      }
      auto result = system.resolve(solver_options);
      stats.resolve_seconds +=
          std::chrono::duration<double>(std::chrono::steady_clock::now() - t_lp)
              .count();
      if (!result) {
        return std::unexpected(std::move(result.error()));
      }
      if (*result != 0) {
        return std::unexpected(Error {
            .code = ErrorCode::SolverError,
            .message = std::format(
                "AC check calibration pass {}: LP not optimal (status {}); "
                "price the reactive / fault-level requirement "
                "(reactive_cost, fault_level_cost)",
                pass,
                *result),
        });
      }
      stats.calibration_passes = pass;
      pt = checker.check(nullptr, /*store=*/true);
      count(pt);
      const auto hz = summarize(pt);
      SPDLOG_INFO(
          "AC check calibration pass {}: {} change(s), obj {}, {}/{} "
          "AC-feasible, {} block(s) with |V| breaches, V min {:.4f}",
          pass,
          changes,
          confidential_value(li.get_obj_value(), 8),
          hz.stats.converged,
          hz.stats.blocks,
          hz.stats.voltage_blocks,
          hz.stats.vmin);
    }
    if (stats.calibration_converged) {
      SPDLOG_INFO("AC check calibration: converged after {} re-solve(s)",
                  stats.calibration_passes);
    } else {
      SPDLOG_WARN(
          "AC check calibration: stopped at ac_check_iterations ({}) with "
          "requirements still rising",
          cfg.iterations);
    }
    write_calibration(system, records);
  }
  if (cfg.mode == AcCheckMode::derate) {
    // Damped fixed point: the first step is full, later ones move the
    // limits / losses by `step` towards the new AC targets; the step is
    // halved whenever the change grows (an oscillation) and grown by 1.25
    // while it shrinks.  An LP that turns infeasible is rolled back to
    // the last solved bounds.
    double step = 1.0;
    double prev_change = inf_v;
    const bool monotone = cfg.strategy == AcDerateStrategy::monotone;
    const bool slopes = cfg.loss_update != AcLossUpdate::constant;
    const bool tangent =
        slopes && system.linear_interface().supports_set_coeff();
    if (slopes && !tangent) {
      SPDLOG_WARN(
          "AC check: the solver cannot update coefficients; "
          "ac_check_loss_update = {} falls back to constant",
          cfg.loss_update == AcLossUpdate::tangent ? "tangent"
                                                   : "loss_factors");
    }
    if (tangent && opts.line_losses_mode() == LineLossesMode::none) {
      SPDLOG_WARN(
          "AC check: ac_check_loss_update = {} needs the LP loss model; "
          "with line_losses_mode = none every line books the constant AC "
          "loss only",
          cfg.loss_update == AcLossUpdate::tangent ? "tangent"
                                                   : "loss_factors");
    }
    std::string stop = "iteration limit";
    int lost_streak = 0;  ///< iterations in a row that lost blocks
    for (int it = 1; it <= cfg.iterations; ++it) {
      // stop before touching the LP: it keeps the last solved bounds
      const double target =
          AcChecker::derate_change(pt, state, monotone, tangent);
      if (it > 1 && target < cfg.derate_tolerance
          && !AcChecker::voltage_out_of_band(pt) && all_feasible(pt))
      {
        stats.derate_converged = true;
        stop = "converged";
        break;
      }
      if (it > 1) {
        // halve on growth (an oscillation), recover slowly on progress
        step = target > prev_change ? std::max(step * 0.5, 0.05) : step * 1.25;
        step = std::min(step, cfg.derate_damping);
      }
      prev_change = target;
      const DerateState last = state;
      const auto last_plan = checker.plan_cols();
      const double change =
          AcChecker::derate_update(pt, state, step, monotone, tangent);
      checker.derate_apply(state);
      if (cfg.voltage_rows) {
        if (const int nv = checker.voltage_rows(pt, state); nv > 0) {
          stats.voltage_rows += nv;
          SPDLOG_INFO(
              "AC check derate iteration {}: {} linear voltage row(s)", it, nv);
        }
      }
      if (cfg.strategy == AcDerateStrategy::capacity_cuts) {
        const int cuts = checker.capacity_cuts(pt);
        stats.capacity_cuts += cuts;
        if (cuts > 0) {
          SPDLOG_INFO(
              "AC check derate iteration {}: {} capacity cut(s)", it, cuts);
        }
      }
      if (cfg.strategy == AcDerateStrategy::freeze
          && it == cfg.freeze_after + 1)
      {
        // the investment of the last re-solve stays; only the operation
        // is derated from here on
        SPDLOG_INFO(
            "AC check derate iteration {}: investment frozen ({} capacity "
            "column(s))",
            it,
            checker.freeze_investment());
      }
      const auto t_lp = std::chrono::steady_clock::now();
      auto result = resolve_lp();
      stats.resolve_seconds +=
          std::chrono::duration<double>(std::chrono::steady_clock::now() - t_lp)
              .count();
      if (!result || *result != 0) {
        SPDLOG_WARN(
            "AC check derate iteration {}: LP not optimal ({}); rolled back "
            "to the iteration {} plan",
            it,
            result ? std::format("status {}", *result) : result.error().message,
            it - 1);
        if (auto back = roll_back(last, last_plan); !back) {
          return std::unexpected(std::move(back.error()));
        }
        stats.derate_rolled_back = true;
        stop = "LP infeasible, rolled back";
        pt = checker.check(&state, /*store=*/true);
        count(pt);
        break;
      }
      // `reactive_invest`: a voltage row the LP leaves with a deficit has
      // no reactive source with headroom: build one at its most sensitive
      // bus and re-solve (re-optimising the investment) until none asks
      bool invest_failed = false;
      for (int round = 0; cfg.voltage_rows && cfg.reactive_invest && round < 4;
           ++round)
      {
        const int nc = checker.invest_for_deficits(state);
        if (nc == 0) {
          break;
        }
        stats.reactive_invest += nc;
        SPDLOG_INFO(
            "AC check derate iteration {}: {} reactive investment "
            "candidate(s) for voltage deficits, re-solving",
            it,
            nc);
        if (auto again = resolve_lp(); !again || *again != 0) {
          SPDLOG_WARN(
              "AC check derate iteration {}: the LP with reactive "
              "investments is not optimal; rolled back",
              it);
          if (auto back = roll_back(last, last_plan); !back) {
            return std::unexpected(std::move(back.error()));
          }
          invest_failed = true;
          break;
        }
      }
      if (invest_failed) {
        stats.derate_rolled_back = true;
        stop = "LP with reactive investments not optimal, rolled back";
        pt = checker.check(&state, /*store=*/true);
        count(pt);
        break;
      }
      stats.resolves = it;
      const int conv_before = converged_of(pt);
      pt = checker.check(&state, /*store=*/true);
      count(pt);
      // a move that loses AC-feasible blocks (Newton diverges at the new
      // dispatch) is halved back towards the last solved state; a block
      // that does not converge books nothing, so it would otherwise look
      // like convergence
      for (int half = 0; half < 4 && converged_of(pt) < conv_before; ++half) {
        SPDLOG_INFO(
            "AC check derate iteration {}: {} AC-feasible block(s) lost, "
            "step halved back",
            it,
            conv_before - converged_of(pt));
        AcChecker::blend_back(last, state, 0.5);
        checker.derate_apply(state);
        auto again = resolve_fixed();
        if (!again || *again != 0) {
          break;
        }
        pt = checker.check(&state, /*store=*/true);
        count(pt);
        step *= 0.5;
      }
      // `reactive_invest`: the blocks a new plan loses size their own
      // reactive support, a floor at the next iteration; a few such
      // iterations in a row are given that chance before the rollback
      bool carry_on = false;
      if (converged_of(pt) < conv_before && cfg.voltage_rows
          && cfg.reactive_invest && lost_streak < 3)
      {
        ++lost_streak;
        carry_on = true;
        SPDLOG_INFO(
            "AC check derate iteration {}: {} AC-infeasible block(s) at the "
            "new plan; their reactive support becomes a floor",
            it,
            conv_before - converged_of(pt));
      } else if (converged_of(pt) >= conv_before) {
        lost_streak = 0;
      }
      if (converged_of(pt) < conv_before && !carry_on) {
        SPDLOG_WARN(
            "AC check derate iteration {}: the AC power flow diverges at "
            "the re-solved dispatch; rolled back to the iteration {} plan",
            it,
            it - 1);
        if (auto back = roll_back(last, last_plan); !back) {
          return std::unexpected(std::move(back.error()));
        }
        stats.derate_rolled_back = true;
        stop = "AC power flow diverged, rolled back";
        pt = checker.check(&state, /*store=*/true);
        count(pt);
        break;
      }
      const double obj = li.get_obj_value();
      history.emplace_back(it, obj, change);
      const auto hz = summarize(pt);
      stats.voltage_deficit = checker.voltage_deficit(state);
      SPDLOG_INFO(
          "AC check derate iteration {}: step {:.3g}, obj {}, max change "
          "{:.4g} MW, {} block(s) with MVA overloads, {}/{} AC-feasible, AC "
          "losses {:.4f} MWh{}",
          it,
          step,
          confidential_value(obj, 8),
          change,
          hz.stats.overload_blocks,
          hz.stats.converged,
          hz.stats.blocks,
          hz.stats.loss_ac_mwh,
          stats.voltage_deficit > 1e-6
              ? std::format(", voltage deficit {:.4f} p.u. ({})",
                            stats.voltage_deficit,
                            cfg.reactive_invest
                                ? "left after the reactive investment"
                                : "no reactive source closes it")
              : std::string {});
    }
    if (!stats.derate_converged && !stats.derate_rolled_back
        && AcChecker::derate_change(pt, state, monotone, tangent)
            < cfg.derate_tolerance
        && !AcChecker::voltage_out_of_band(pt) && all_feasible(pt))
    {
      stats.derate_converged = true;
      stop = "converged";
    }
    if (stats.derate_converged) {
      SPDLOG_INFO("AC check derate: converged after {} re-solve(s)",
                  stats.resolves);
    } else {
      SPDLOG_WARN(
          "AC check derate: stopped ({}) after {} re-solve(s), gap to the "
          "AC targets {:.4g} MW > {:.4g}; the outputs are the last solved "
          "plan and its AC check",
          stop,
          stats.resolves,
          AcChecker::derate_change(pt, state, monotone, tangent),
          cfg.derate_tolerance);
    }
    stats.derate_gap = AcChecker::derate_change(pt, state, monotone, tangent);
    if (reopt) {
      SPDLOG_INFO(
          "AC check derate: {} MIP re-solve(s) with the investment released "
          "(cap {})",
          stats.mip_resolves,
          cfg.max_mip_resolves);
    }
  }
  auto horizon = summarize(pt);
  horizon.reactive_step = cfg.reactive_step;
  horizon.candidate_model = cfg.candidate_model;
  horizon.candidate_cost = cfg.candidate_cost;
  const auto t_rep = std::chrono::steady_clock::now();
  write_report(system, history, pt, horizon);
  stats.reactive_invest_mvar = checker.report_invest(
      std::filesystem::path(system.options().output_directory()),
      std::format("s{}_p{}", system.scene().uid(), system.phase().uid()));
  if (cfg.blocks == AcCheckBlocks::selected) {
    write_selection(system, checker.selection());
  }
  if (cfg.emit_operating_points) {
    write_operating_points(system, checker.operating_points());
  }
  stats.report_seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t_rep)
          .count();
  {
    const auto [prep, pool, red, blk] = checker.phase_seconds();
    stats.prepare_seconds = prep;
    stats.pool_seconds = pool;
    stats.reduce_seconds = red;
    stats.block_seconds = blk;
    stats.pool_tasks = checker.pool_tasks();
  }
  const double secs =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
          .count();
  const auto& hs = horizon.stats;
  SPDLOG_INFO(
      "AC check ({}): {}/{} block(s) converged, V {}; {} block(s) with MVA "
      "overloads, {} with PV->PQ switching / slack Q beyond range, {} with "
      "|V| limit breaches, {} pushing units beyond pmin/pmax; losses AC "
      "{:.4f} MWh vs DC {:.4f} MWh; {:.2f} ms/block (max {:.2f}); {:.2f} s",
      cfg.mode == AcCheckMode::derate ? "derate" : "report",
      hs.converged,
      hs.blocks,
      hs.converged > 0 ? std::format("{:.4f} ({}) to {:.4f} ({})",
                                     hs.vmin,
                                     horizon.vmin_at,
                                     hs.vmax,
                                     horizon.vmax_at)
                       : std::string {"-"},
      hs.overload_blocks,
      hs.q_limit_blocks,
      hs.voltage_blocks,
      hs.beyond_limit_blocks,
      hs.loss_ac_mwh,
      hs.loss_dc_mwh,
      hs.blocks > 0 ? 1e3 * hs.seconds / hs.blocks : 0.0,
      1e3 * horizon.max_seconds,
      secs);
  for (const auto* w : horizon.worst) {
    if (w->overloads == 0 && w->v_violations == 0) {
      continue;
    }
    SPDLOG_INFO(
        "  block s{} t{} b{}: max loading {:.3f} ('{}'), {} overload(s), "
        "worst |V| breach {:.4f} p.u. at '{}'",
        w->scenario,
        w->stage,
        w->block,
        w->max_loading,
        w->overload_line,
        w->overloads,
        w->v_violation,
        w->v_violation_at);
  }
  if (hs.converged < hs.blocks) {
    SPDLOG_WARN("AC check: {} block(s) did not converge",
                hs.blocks - hs.converged);
  }
  SPDLOG_INFO(
      "AC check: {} power-flow sweep(s), {} Newton iteration(s), {} warm "
      "start(s), {} flat-start fallback(s); {} DC start(s), {} redone flat",
      stats.checks,
      stats.nr_iterations,
      stats.warm_starts,
      stats.warm_fallbacks,
      stats.dc_starts,
      stats.dc_fallbacks);
  if (stats.low_voltage_rejects > 0) {
    SPDLOG_INFO(
        "AC check: {} Newton solution(s) rejected as a low-voltage branch "
        "(a bus below ac_check_vmin_floor = {} p.u.)",
        stats.low_voltage_rejects,
        cfg.vmin_floor);
  }
  const auto& lu = checker.lu_tally();
  stats.linear_solver = checker.backend();
  stats.lu_analyses = lu.analyses;
  stats.lu_factors = lu.factors;
  stats.lu_refactors = lu.refactors;
  stats.lu_repivots = lu.repivots;
  stats.lu_solves = lu.solves;
  stats.lu_dense_fallbacks = lu.dense;
  stats.lu_jac_nnz = lu.jac_nnz;
  stats.lu_fill_nnz = lu.fill_nnz;
  stats.lu_task_bytes = lu.task_bytes;
  stats.lu_factor_seconds = lu.factor_s;
  stats.lu_solve_seconds = lu.solve_s;
  SPDLOG_INFO(
      "AC check linear solver: {}{}, {} analyses ({} distinct patterns, "
      "shared), "
      "{} factors, {} refactors ({} re-pivoted), {} solves, {} dense "
      "fallbacks; nnz(J) {}, nnz(L+U) {}, {} KiB LU per task",
      sparse_lu::backend_name(stats.linear_solver),
      cfg.linear_auto ? " (auto)" : "",
      lu.analyses,
      checker.symbolics().size(),
      lu.factors,
      lu.refactors,
      lu.repivots,
      lu.solves,
      lu.dense,
      lu.jac_nnz,
      lu.fill_nnz,
      lu.task_bytes / 1024);
  stats.blocks = hs.blocks;
  stats.horizon_blocks = cfg.blocks == AcCheckBlocks::selected
      ? checker.horizon_blocks()
      : hs.blocks;
  stats.converged = hs.converged;
  stats.overload_blocks = hs.overload_blocks;
  stats.q_limit_blocks = hs.q_limit_blocks;
  stats.voltage_blocks = hs.voltage_blocks;
  stats.beyond_limit_blocks = hs.beyond_limit_blocks;
  stats.vmin = hs.vmin;
  stats.vmax = hs.vmax;
  stats.loss_ac_mwh = hs.loss_ac_mwh;
  stats.loss_dc_mwh = hs.loss_dc_mwh;
  stats.seconds = secs;
  SPDLOG_INFO(
      "AC check time: {:.3f} s = prepare {:.3f} + block pool {:.3f} ({} "
      "tasks, {:.1f} busy threads) + reduce {:.3f} + LP re-solves {:.3f} + "
      "report {:.3f}",
      secs,
      stats.prepare_seconds,
      stats.pool_seconds,
      stats.pool_tasks,
      stats.pool_seconds > 0.0 ? stats.block_seconds / stats.pool_seconds : 0.0,
      stats.reduce_seconds,
      stats.resolve_seconds,
      stats.report_seconds);
  return stats;
}

std::string ac_check_lu_dump_label(
    ScenarioUid su, StageUid tu, BlockUid bu, int island, std::size_t n_buses)
{
  return std::format("acpf_s{}_t{}_b{}_isl{}_n{}",
                     su.value(),
                     tu.value(),
                     bu.value(),
                     island,
                     n_buses);
}

}  // namespace gtopt
