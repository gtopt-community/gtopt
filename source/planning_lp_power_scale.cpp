// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial

/**
 * @file      planning_lp_power_scale.cpp
 * @brief     Per-area power base for LinDistFlow zones
 *            (`model_options.power_scale_mode = "area"`)
 *
 * A distribution feeder carries 1e-3..1e1 MW against transmission
 * 1e2..1e3 MW, and its voltage-drop rows `w_a − w_b − kr·P − kx·Q = 0`
 * carry `kr, kx = 2r/V², 2x/V²` [1/MW] far from 1.  `area` gives each
 * LinDistFlow area (connected set of zone buses) one column scale
 * `s_a = 1 / median(|kr| + |kx|)` (physical = LP × s_a) on every power
 * column of the area, so the median drop coefficient is O(1).  Only
 * columns are scaled: bus-balance duals stay in $/MWh, reduced costs
 * and primal outputs unscale through the column scale.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <map>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include <gtopt/battery.hpp>
#include <gtopt/battery_lp.hpp>
#include <gtopt/bus.hpp>
#include <gtopt/demand.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/generator.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/line.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sparse_col.hpp>

namespace gtopt
{

namespace
{

/// Clamp range of the area scale.
constexpr double kMinAreaScale = 1e-4;
constexpr double kMaxAreaScale = 1e3;
/// A scalar bound above `kSentinelFactor × (area load + finite
/// generation)` is a "no bound" sentinel and is clamped to that value.
constexpr double kSentinelFactor = 100.0;

/// Largest entry of a scalar / per-stage / per-(stage, block) schedule;
/// nullopt for a file schedule or an unset field.
template<typename OptFS>
[[nodiscard]] std::optional<double> sched_max(const OptFS& fs)
{
  if (!fs.has_value()) {
    return std::nullopt;
  }
  std::optional<double> out;
  std::visit(
      [&]<typename T>(const T& v)
      {
        if constexpr (std::is_same_v<T, Real>) {
          out = v;
        } else if constexpr (std::is_same_v<T, std::vector<Real>>) {
          if (!v.empty()) {
            out = *std::ranges::max_element(v);
          }
        } else if constexpr (std::is_same_v<T,
                                            std::vector<std::vector<Real>>>) {
          for (const auto& row : v) {
            for (const auto x : row) {
              out = out ? std::max(*out, x) : x;
            }
          }
        }
      },
      *fs);
  return out;
}

/// Clamp every finite entry with |x| above @p limit to ±@p limit
/// (scalar / vector schedules only); returns true when an entry changed.
template<typename OptFS>
bool clamp_sched(OptFS& fs, double limit, double solver_infinity)
{
  if (!fs.has_value()) {
    return false;
  }
  bool changed = false;
  const auto clamp_one = [&](Real& x)
  {
    if (std::isfinite(x) && !is_infinity(std::abs(x), solver_infinity)
        && std::abs(x) > limit)
    {
      x = std::copysign(limit, x);
      changed = true;
    }
  };
  if constexpr (std::is_same_v<OptFS, OptReal>) {
    clamp_one(*fs);
  } else {
    std::visit(
        [&]<typename T>(T& v)
        {
          if constexpr (std::is_same_v<T, Real>) {
            clamp_one(v);
          } else if constexpr (std::is_same_v<T, std::vector<Real>>) {
            std::ranges::for_each(v, clamp_one);
          } else if constexpr (std::is_same_v<T,
                                              std::vector<std::vector<Real>>>) {
            for (auto& row : v) {
              std::ranges::for_each(row, clamp_one);
            }
          }
        },
        *fs);
  }
  return changed;
}

/// Round to the nearest power of two (exact in binary floating point,
/// so the column change of variable adds no rounding noise).
[[nodiscard]] double round_pow2(double v)
{
  return std::exp2(std::round(std::log2(v)));
}

class UnionFind
{
public:
  explicit UnionFind(std::size_t n)
      : m_parent_(n)
  {
    std::ranges::iota(m_parent_, std::size_t {0});
  }

  [[nodiscard]] std::size_t find(std::size_t b)
  {
    while (m_parent_[b] != b) {
      m_parent_[b] = m_parent_[m_parent_[b]];
      b = m_parent_[b];
    }
    return b;
  }

  void unite(std::size_t a, std::size_t b) { m_parent_[find(a)] = find(b); }

private:
  std::vector<std::size_t> m_parent_;
};

/// (class, variable, uid) entries of `variable_scales`, plus the
/// (class, variable) wildcards (uid unset): `contains` answers what the
/// former linear scan did — an exact entry or a wildcard.
class ScaleEntryIndex
{
public:
  explicit ScaleEntryIndex(std::span<const VariableScale> scales)
  {
    m_exact_.reserve(scales.size());
    for (const auto& vs : scales) {
      insert(vs.class_name, vs.variable, vs.uid);
    }
  }

  void insert(std::string_view cls, std::string_view var, Uid uid)
  {
    m_exact_.insert(key(cls, var, uid));
    if (uid == unknown_uid) {
      m_wild_.insert(key(cls, var, unknown_uid));
    }
  }

  [[nodiscard]] bool contains(std::string_view cls,
                              std::string_view var,
                              Uid uid) const
  {
    return m_exact_.contains(key(cls, var, uid))
        || m_wild_.contains(key(cls, var, unknown_uid));
  }

private:
  [[nodiscard]] static std::string key(std::string_view cls,
                                       std::string_view var,
                                       Uid uid)
  {
    std::string k;
    k.reserve(cls.size() + var.size() + 24);
    k.append(cls);
    k.push_back('\0');
    k.append(var);
    k.push_back('\0');
    k.append(std::to_string(uid));
    return k;
  }

  std::unordered_set<std::string> m_exact_;
  std::unordered_set<std::string> m_wild_;
};

}  // namespace

void PlanningLP::auto_scale_power_areas(Planning& planning,
                                        double solver_infinity)
{
  const PlanningOptionsLP options(planning.options);
  if (options.power_scale_mode() != PowerScaleMode::area) {
    return;
  }
  if (!options.use_lindistflow()) {
    SPDLOG_WARN(
        "power_scale_mode=area: needs network_model=lindistflow on a "
        "multi-bus network; ignored");
    return;
  }

  auto& sys = planning.system;
  auto& scales = planning.options.variable_scales;
  const auto nbus = sys.bus_array.size();
  if (nbus == 0) {
    return;
  }

  // ── Bus lookup and LinDistFlow zone flags ─────────────────────────
  std::unordered_map<Uid, std::size_t> by_uid;
  std::unordered_map<std::string, std::size_t> by_name;
  std::vector<bool> ldf(nbus, false);
  for (std::size_t b = 0; b < nbus; ++b) {
    const auto& bus = sys.bus_array[b];
    by_uid.emplace(bus.uid, b);
    by_name.emplace(bus.name, b);
    ldf[b] = options.ldf_zone(bus);
  }
  const auto bus_index = [&](const SingleId& id) -> std::optional<std::size_t>
  {
    if (const auto* u = std::get_if<Uid>(&id)) {
      if (const auto it = by_uid.find(*u); it != by_uid.end()) {
        return it->second;
      }
    } else if (const auto* n = std::get_if<Name>(&id)) {
      if (const auto it = by_name.find(*n); it != by_name.end()) {
        return it->second;
      }
    }
    return std::nullopt;
  };

  // ── Areas: connected components of zone buses over zone lines ─────
  UnionFind uf(nbus);
  for (const auto& line : sys.line_array) {
    const auto a = bus_index(line.bus_a);
    const auto b = bus_index(line.bus_b);
    if (a && b && ldf[*a] && ldf[*b]) {
      uf.unite(*a, *b);
    }
  }

  // Drop coefficients k = |kr| + |kx| [1/MW] per area root.
  std::unordered_map<std::size_t, std::vector<double>> area_k;
  for (const auto& line : sys.line_array) {
    const auto a = bus_index(line.bus_a);
    const auto b = bus_index(line.bus_b);
    if (!a || !b || !ldf[*a] || !ldf[*b]) {
      continue;
    }
    const double vkv = sched_max(line.voltage)
                           .value_or(sys.bus_array[*b].voltage.value_or(1.0));
    const double v2 = vkv > 0.0 ? vkv * vkv : 1.0;
    const double r = std::abs(sched_max(line.resistance).value_or(0.0));
    const double x = std::abs(sched_max(line.reactance).value_or(0.0));
    const double k = 2.0 * (r + x) / v2;
    if (k > 0.0 && std::isfinite(k)) {
      area_k[uf.find(*a)].push_back(k);
    }
  }

  // Ordered by area root: the per-area log lines below follow it.
  std::map<std::size_t, double> area_scale;
  for (auto& [root, ks] : area_k) {
    const auto mid = ks.begin() + static_cast<std::ptrdiff_t>(ks.size() / 2);
    std::ranges::nth_element(ks, mid);
    const double s =
        std::clamp(round_pow2(1.0 / *mid), kMinAreaScale, kMaxAreaScale);
    if (s != 1.0) {
      area_scale.emplace(root, s);
    }
  }
  if (area_scale.empty()) {
    SPDLOG_INFO("  power_scale_mode=area: every area keeps scale 1");
    return;
  }
  const auto scale_of_bus = [&](std::optional<std::size_t> b) -> double
  {
    if (!b || !ldf[*b]) {
      return 1.0;
    }
    const auto it = area_scale.find(uf.find(*b));
    return it != area_scale.end() ? it->second : 1.0;
  };
  const auto root_of_bus =
      [&](std::optional<std::size_t> b) -> std::optional<std::size_t>
  {
    if (!b || !ldf[*b]) {
      return std::nullopt;
    }
    return uf.find(*b);
  };

  // Explicit user entries win: an entry for (class, variable, uid), or
  // the (class, variable) wildcard (uid unset), suppresses the area
  // scale.  Indexed once (hash sets, O(1) per lookup): a linear scan
  // per added entry was O(N²) on large feeders (59k lines × 14 line
  // variables).  Appended entries join the index, as the scan saw them.
  ScaleEntryIndex index {scales};
  std::size_t n_entries = 0;
  const auto add = [&](std::string_view cls,
                       std::string_view var,
                       Uid uid,
                       const Name& name,
                       double s)
  {
    if (s == 1.0 || index.contains(cls, var, uid)) {
      return;
    }
    scales.push_back(VariableScale {
        .class_name {std::string {cls}},
        .variable {std::string {var}},
        .uid = uid,
        .scale = s,
        .name {name},
    });
    index.insert(cls, var, uid);
    ++n_entries;
  };

  // ── Sentinel reference per area: load + finite generation ──────────
  std::unordered_map<std::size_t, double> area_ref;
  for (const auto& dem : sys.demand_array) {
    if (const auto root = root_of_bus(bus_index(dem.bus))) {
      area_ref[*root] += std::abs(sched_max(dem.lmax).value_or(0.0));
    }
  }
  // A generator bound is a sentinel when it dwarfs the area's load.
  const auto is_sentinel = [&](double v, std::size_t root)
  {
    const auto it = area_ref.find(root);
    return it != area_ref.end() && it->second > 0.0
        && v > kSentinelFactor * it->second;
  };
  for (const auto& gen : sys.generator_array) {
    if (const auto root = root_of_bus(bus_index(gen.bus))) {
      const auto pmax = sched_max(gen.pmax);
      if (pmax && std::isfinite(*pmax) && !is_infinity(*pmax, solver_infinity)
          && !is_sentinel(*pmax, *root))
      {
        area_ref[*root] += std::abs(*pmax);
      }
    }
  }

  // ── Column scales and sentinel clamps ──────────────────────────────
  const auto gen_cls = Generator::class_name.full_name();
  const auto dem_cls = Demand::class_name.full_name();
  const auto line_cls = Line::class_name.full_name();
  const auto bat_cls = Battery::class_name.full_name();
  std::size_t n_clamped = 0;
  const auto clamp_at = [&](auto& fs, std::size_t root)
  {
    const auto it = area_ref.find(root);
    if (it == area_ref.end() || it->second <= 0.0) {
      return;
    }
    if (clamp_sched(fs, kSentinelFactor * it->second, solver_infinity)) {
      ++n_clamped;
    }
  };

  for (auto& gen : sys.generator_array) {
    const auto b = bus_index(gen.bus);
    const double s = scale_of_bus(b);
    if (s == 1.0) {
      continue;
    }
    add(gen_cls, GeneratorLP::GenerationName, gen.uid, gen.name, s);
    add(gen_cls, GeneratorLP::QgenName, gen.uid, gen.name, s);
    const auto root_opt = root_of_bus(b);
    if (!root_opt) {
      continue;
    }
    const auto root = *root_opt;
    clamp_at(gen.pmax, root);
    clamp_at(gen.pmin, root);
    clamp_at(gen.capacity, root);
    clamp_at(gen.qmax, root);
    clamp_at(gen.qmin, root);
  }
  for (const auto& dem : sys.demand_array) {
    const double s = scale_of_bus(bus_index(dem.bus));
    add(dem_cls, DemandLP::LoadName, dem.uid, dem.name, s);
    add(dem_cls, DemandLP::LoadSegName, dem.uid, dem.name, s);
  }
  for (const auto& bat : sys.battery_array) {
    if (bat.bus) {
      const double s = scale_of_bus(bus_index(*bat.bus));
      add(bat_cls, BatteryLP::FinpName, bat.uid, bat.name, s);
      add(bat_cls, BatteryLP::FoutName, bat.uid, bat.name, s);
      if (options.battery_flow_mode(bat.flow_mode) == BatteryFlowMode::single) {
        add(bat_cls, BatteryLP::FlowName, bat.uid, bat.name, s);
      }
    }
  }
  for (auto& line : sys.line_array) {
    const auto a = bus_index(line.bus_a);
    const auto b = bus_index(line.bus_b);
    const double sa = scale_of_bus(a);
    const double sb = scale_of_bus(b);
    const bool internal = a && b && ldf[*a] && ldf[*b];
    // Boundary (interface transformer) line: the larger base, so its
    // coefficient in the transmission balance is not shrunk.
    const double s = internal ? sa : std::max({sa, sb, 1.0});
    if (s == 1.0) {
      continue;
    }
    // Every MW / MVAr column of the line: flows, piecewise segments,
    // losses, |flow| and the reactive-loss and boundary-Q columns
    // (integer columns keep scale 1 in `LinearProblem::add_col`).
    for (const auto var : {LineLP::FlowpName,
                           LineLP::FlownName,
                           LineLP::FlowsName,
                           LineLP::FlowAbsName,
                           std::string_view {"flowp_seg"},
                           std::string_view {"flown_seg"},
                           LineLP::LosspName,
                           LineLP::LossnName,
                           LineLP::LossName,
                           std::string_view {"loss_overflow"},
                           LineLP::QflowName,
                           LineLP::QLossDirName,
                           LineLP::QLossSegName,
                           LineLP::BoundaryQAbsName,
                           LineLP::BoundaryPinName})
    {
      add(line_cls, var, line.uid, line.name, s);
    }
    if (const auto root_a = internal ? root_of_bus(a) : std::nullopt) {
      clamp_at(line.tmax_ab, *root_a);
      clamp_at(line.tmax_ba, *root_a);
    }
  }

  for (const auto& [root, s] : area_scale) {
    SPDLOG_INFO(
        "  power_scale_mode=area: area of bus '{}' scale {:.6g} MW per LP "
        "unit",
        sys.bus_array[root].name,
        s);
  }
  SPDLOG_INFO(
      "  power_scale_mode=area: {} area(s), {} column scale(s), {} "
      "sentinel bound(s) clamped to {}x the area load + generation",
      area_scale.size(),
      n_entries,
      n_clamped,
      kSentinelFactor);
}

}  // namespace gtopt
