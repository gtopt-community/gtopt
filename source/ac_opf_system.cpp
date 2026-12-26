/**
 * @file      ac_opf_system.cpp
 * @brief     AC-OPF of gtopt's solved dispatch (see ac_opf_system.hpp)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <deque>
#include <filesystem>
#include <format>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <numbers>
#include <numeric>
#include <set>
#include <stdexcept>
#include <variant>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#  include <arrow/io/api.h>
#endif
#include <gtopt/ac_check.hpp>
#include <gtopt/ac_network.hpp>
#include <gtopt/ac_opf_system.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/capacitor_lp.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/lindistflow.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/saturating.hpp>
#include <gtopt/solver_monitor.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/warn_once.hpp>
#include <gtopt/work_pool.hpp>

namespace gtopt
{

namespace
{

constexpr double opf_nan_v = std::numeric_limits<double>::quiet_NaN();
constexpr double opf_inf_v = std::numeric_limits<double>::infinity();

[[nodiscard]] std::string opf_lower(std::string_view t)
{
  std::string s(t);
  std::ranges::transform(s,
                         s.begin(),
                         [](unsigned char c)
                         { return static_cast<char>(std::tolower(c)); });
  return s;
}

}  // namespace

double ac_opf_shed_cost(bool load_shed, double demand_fail_cost) noexcept
{
  return load_shed
      ? std::max(PlanningOptionsLP::voll_fallback_price, demand_fail_cost)
      : 0.0;
}

AcOpfConfig AcOpfConfig::from(const ModelOptions& mo)
{
  AcOpfConfig c;
  const auto mode = opf_lower(mo.ac_opf_mode.value_or(
      DefaultRef<std::string> {"model", "ac-opf-mode"}));
  if (mode == "off") {
    c.mode = AcOpfMode::off;
  } else if (mode == "validate") {
    c.mode = AcOpfMode::validate;
  } else if (mode == "redispatch") {
    c.mode = AcOpfMode::redispatch;
  } else if (mode == "cost") {
    c.mode = AcOpfMode::cost;
  } else {
    throw std::invalid_argument(std::format(
        "ac_opf_mode '{}': expected off, validate, redispatch or cost", mode));
  }
  const auto solver = opf_lower(mo.ac_opf_solver.value_or(
      DefaultRef<std::string> {"model", "ac-opf-solver"}));
  if (solver == "slp") {
    c.method = acopf::Method::slp;
  } else if (solver == "ipopt") {
    c.method = acopf::Method::ipopt;
  } else {
    throw std::invalid_argument(
        std::format("ac_opf_solver '{}': expected slp or ipopt", solver));
  }
  const auto blocks = opf_lower(mo.ac_opf_blocks.value_or(
      DefaultRef<std::string> {"model", "ac-opf-blocks"}));
  if (blocks != "selected" && blocks != "all") {
    throw std::invalid_argument(
        std::format("ac_opf_blocks '{}': expected selected or all", blocks));
  }
  c.all_blocks = blocks == "all";
  const auto warm = opf_lower(mo.ac_opf_warm_start.value_or(
      DefaultRef<std::string> {"model", "ac-opf-warm-start"}));
  static const std::map<std::string, AcOpfWarm, std::less<>> warms {
      {"none", AcOpfWarm::none},
      {"power_flow", AcOpfWarm::power_flow},
      {"previous_iteration", AcOpfWarm::previous_iteration},
      {"scenario", AcOpfWarm::scenario},
      {"neighbor_block", AcOpfWarm::neighbor_block},
      {"automatic", AcOpfWarm::automatic},
  };
  const auto wit = warms.find(warm);
  if (wit == warms.end()) {
    throw std::invalid_argument(
        std::format("ac_opf_warm_start '{}': expected none, power_flow, "
                    "previous_iteration, scenario, neighbor_block or automatic",
                    warm));
  }
  c.warm = wit->second;
  c.nlp_linear_solver = opf_lower(mo.ac_opf_nlp_linear_solver.value_or(
      DefaultRef<std::string> {"model", "ac-opf-nlp-linear-solver"}));
  if (c.nlp_linear_solver == "auto") {
    c.nlp_linear_solver.clear();
  }
  c.tolerance = mo.ac_opf_tolerance.value_or(
      DefaultRef<Real> {"model", "ac-opf-tolerance"});
  c.max_iterations = static_cast<int>(mo.ac_opf_max_iterations.value_or(
      DefaultRef<Int> {"model", "ac-opf-max-iterations"}));
  c.nlp_max_iterations = static_cast<int>(mo.ac_opf_nlp_max_iterations.value_or(
      DefaultRef<Int> {"model", "ac-opf-nlp-max-iterations"}));
  c.load_shed = mo.ac_opf_load_shed.value_or(
      DefaultRef<Bool> {"model", "ac-opf-load-shed"});
  c.redispatch_premium = mo.ac_opf_redispatch_premium.value_or(
      DefaultRef<Real> {"model", "ac-opf-redispatch-premium"});
  c.vmin = mo.ac_opf_vmin.value_or(DefaultRef<Real> {"model", "ac-opf-vmin"});
  c.vmax = mo.ac_opf_vmax.value_or(DefaultRef<Real> {"model", "ac-opf-vmax"});
  if (!(c.tolerance > 0.0) || c.max_iterations < 1 || c.nlp_max_iterations < 1
      || !(c.vmax >= c.vmin) || c.redispatch_premium < 0.0)
  {
    throw std::invalid_argument(
        "ac_opf: tolerance > 0, max_iterations >= 1, nlp_max_iterations >= "
        "1, vmax >= vmin and redispatch_premium >= 0 required");
  }
  return c;
}

std::string_view to_string(AcOpfUnitElement e) noexcept
{
  switch (e) {
    case AcOpfUnitElement::generator:
      return "generator";
    case AcOpfUnitElement::capacitor:
      return "capacitor";
  }
  return "unknown";
}

// ---- warm cache ----

void AcOpfWarmCache::store(const Key& key,
                           const acopf::Result& r,
                           std::vector<int> bus_uids,
                           std::vector<AcOpfUnitKey> unit_keys,
                           std::uint64_t signature)
{
  Entry e {
      .w = r.warm_out,
      .bus_uids = std::move(bus_uids),
      .unit_keys = std::move(unit_keys),
  };
  e.w.v = {};  // never keep a span
  e.w.signature = signature;
  const std::scoped_lock lock(m_mutex_);
  m_entries_[key] = std::move(e);
}

std::optional<acopf::WarmStart> AcOpfWarmCache::fetch(
    const Key& key,
    const std::vector<int>& bus_uids,
    const std::vector<AcOpfUnitKey>& unit_keys,
    std::uint64_t signature) const
{
  const std::scoped_lock lock(m_mutex_);
  const auto it = m_entries_.find(key);
  if (it == m_entries_.end()) {
    return std::nullopt;
  }
  const auto& e = it->second;
  if (e.bus_uids == bus_uids && e.unit_keys == unit_keys
      && e.w.signature == signature)
  {
    return e.w;  // same structure: primal, duals, basis, NLP state
  }
  // remap the primal and the prices by bus uid / unit key (element
  // class + uid: every switched bank is its own unit); solver state is
  // dropped
  acopf::WarmStart w;
  std::map<int, std::size_t> bi;
  for (std::size_t i = 0; i < e.bus_uids.size(); ++i) {
    bi[e.bus_uids[i]] = i;
  }
  std::map<AcOpfUnitKey, std::size_t> ui;
  for (std::size_t k = 0; k < e.unit_keys.size(); ++k) {
    ui[e.unit_keys[k]] = k;
  }
  const auto pick = [](const std::vector<double>& v, std::size_t i, double d)
  { return i < v.size() ? v[i] : d; };
  int hits = 0;
  for (const int u : bus_uids) {
    const auto f = bi.find(u);
    const bool ok = f != bi.end();
    hits += ok ? 1 : 0;
    w.vm.push_back(ok ? pick(e.w.vm, f->second, 1.0) : 1.0);
    w.va.push_back(ok ? pick(e.w.va, f->second, 0.0) : 0.0);
    w.lam_p.push_back(ok ? pick(e.w.lam_p, f->second, 0.0) : 0.0);
    w.lam_q.push_back(ok ? pick(e.w.lam_q, f->second, 0.0) : 0.0);
  }
  for (const auto& u : unit_keys) {
    const auto f = ui.find(u);
    w.pg.push_back(f != ui.end() ? pick(e.w.pg, f->second, opf_nan_v)
                                 : opf_nan_v);
    w.qg.push_back(f != ui.end() ? pick(e.w.qg, f->second, opf_nan_v)
                                 : opf_nan_v);
  }
  if (hits == 0) {
    return std::nullopt;
  }
  return w;
}

void AcOpfWarmCache::clear()
{
  const std::scoped_lock lock(m_mutex_);
  m_entries_.clear();
}

std::size_t AcOpfWarmCache::size() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_entries_.size();
}

namespace
{
struct WarmCacheRegistry
{
  std::mutex mutex;
  std::map<std::pair<int, int>, std::unique_ptr<AcOpfWarmCache>> all;
};

WarmCacheRegistry& warm_cache_registry()
{
  static WarmCacheRegistry r;
  return r;
}
}  // namespace

AcOpfWarmCache& AcOpfWarmCache::of(int scene_uid, int phase_uid)
{
  auto& r = warm_cache_registry();
  const std::scoped_lock lock(r.mutex);
  auto& p = r.all[{scene_uid, phase_uid}];
  if (!p) {
    p = std::make_unique<AcOpfWarmCache>();
  }
  return *p;
}

void AcOpfWarmCache::clear_all()
{
  auto& r = warm_cache_registry();
  const std::scoped_lock lock(r.mutex);
  for (auto& [key, cache] : r.all) {
    cache->clear();
  }
}

namespace
{

/// A long-form output table (int / double / string columns).
class OpfTable
{
public:
  using Column = std::
      variant<std::vector<int>, std::vector<double>, std::vector<std::string>>;
  explicit OpfTable(std::vector<std::pair<std::string, int>> spec)
  {
    for (auto& [name, kind] : spec) {
      m_names_.push_back(std::move(name));
      if (kind == 0) {
        m_cols_.emplace_back(std::vector<int> {});
      } else if (kind == 1) {
        m_cols_.emplace_back(std::vector<double> {});
      } else {
        m_cols_.emplace_back(std::vector<std::string> {});
      }
    }
  }
  /// Append one row: values in column order.
  void row(std::initializer_list<std::variant<int, double, std::string>> vals)
  {
    std::size_t c = 0;
    for (const auto& v : vals) {
      std::visit(
          [&](auto& col)
          {
            using T = std::decay_t<decltype(col)>::value_type;
            col.push_back(std::get<T>(v));
          },
          m_cols_[c++]);
    }
  }
  [[nodiscard]] std::size_t rows() const
  {
    return std::visit([](const auto& c) { return c.size(); }, m_cols_.front());
  }
  void merge(OpfTable o)
  {
    for (std::size_t c = 0; c < m_cols_.size(); ++c) {
      std::visit(
          [&](auto& a)
          {
            auto& b = std::get<std::decay_t<decltype(a)>>(o.m_cols_[c]);
            a.insert(a.end(),
                     std::make_move_iterator(b.begin()),
                     std::make_move_iterator(b.end()));
          },
          m_cols_[c]);
    }
  }
  /// Write as `<stem>.parquet` / `<stem>.csv` per @p format, through the
  /// element-output writer (`write_output_table`).
  [[nodiscard]] bool write(const std::filesystem::path& stem,
                           std::string_view format,
                           std::string_view compression) const
  {
#if GTOPT_USE_ARROW
    std::vector<std::shared_ptr<arrow::Field>> fields;
    std::vector<std::shared_ptr<arrow::Array>> arrays;
    for (std::size_t c = 0; c < m_cols_.size(); ++c) {
      std::shared_ptr<arrow::Array> arr;
      bool ok = true;
      std::visit(
          [&](const auto& col)
          {
            using T = std::decay_t<decltype(col)>::value_type;
            if constexpr (std::is_same_v<T, int>) {
              arrow::Int32Builder b;
              ok = b.AppendValues(col).ok() && b.Finish(&arr).ok();
              fields.push_back(arrow::field(m_names_[c], arrow::int32()));
            } else if constexpr (std::is_same_v<T, double>) {
              arrow::DoubleBuilder b;
              ok = b.AppendValues(col).ok() && b.Finish(&arr).ok();
              fields.push_back(arrow::field(m_names_[c], arrow::float64()));
            } else {
              arrow::StringBuilder b;
              ok = b.AppendValues(col).ok() && b.Finish(&arr).ok();
              fields.push_back(arrow::field(m_names_[c], arrow::utf8()));
            }
          },
          m_cols_[c]);
      if (!ok) {
        return false;
      }
      arrays.push_back(std::move(arr));
    }
    const auto table = arrow::Table::Make(arrow::schema(fields), arrays);
    return write_output_table(format, stem, table, compression).ok();
#else
    std::vector<Field> fields;
    std::vector<std::shared_ptr<ColumnArray>> arrays;
    for (std::size_t c = 0; c < m_cols_.size(); ++c) {
      std::shared_ptr<ColumnArray> arr;
      std::visit(
          [&](const auto& col)
          {
            using T = std::decay_t<decltype(col)>::value_type;
            if constexpr (std::is_same_v<T, int>) {
              Int32Builder b;
              b.reserve(col.size());
              for (const auto v : col) {
                b.append(v);
              }
              arr = b.finish();
              fields.push_back(
                  {.name = m_names_[c], .type = ColumnType::int32});
            } else if constexpr (std::is_same_v<T, double>) {
              DoubleBuilder b;
              b.reserve(col.size());
              for (const auto v : col) {
                b.append(v);
              }
              arr = b.finish();
              fields.push_back(
                  {.name = m_names_[c], .type = ColumnType::float64});
            } else {
              StringBuilder b;
              b.reserve(col.size());
              for (const auto& v : col) {
                b.append(v);
              }
              arr = b.finish();
              fields.push_back(
                  {.name = m_names_[c], .type = ColumnType::string});
            }
          },
          m_cols_[c]);
      arrays.push_back(std::move(arr));
    }
    const auto table = make_table(std::move(fields), std::move(arrays));
    return write_output_table(format, stem, table, compression).has_value();
#endif
  }

private:
  std::vector<std::string> m_names_;
  std::vector<Column> m_cols_;
};

[[nodiscard]] OpfTable block_table()
{
  return OpfTable(
      {{"scenario", 0},      {"stage", 0},         {"block", 0},
       {"status", 2},        {"method", 2},        {"solver", 2},
       {"objective", 1},     {"cost_ac", 1},       {"cost_dc", 1},
       {"cost_gap", 1},      {"redispatch_mw", 1}, {"redispatch_cost", 1},
       {"slack_p_mw", 1},    {"slack_q_mvar", 1},  {"shed_mw", 1},
       {"max_mismatch", 1},  {"binding", 0},       {"iterations", 0},
       {"lp_iterations", 0}, {"seconds", 1},       {"warm", 2},
       {"fallback", 0}});
}
[[nodiscard]] OpfTable bus_table()
{
  return OpfTable({{"scenario", 0},
                   {"stage", 0},
                   {"block", 0},
                   {"uid", 0},
                   {"vm", 1},
                   {"va", 1},
                   {"lmp_p", 1},
                   {"lmp_q", 1},
                   {"lmp_dc", 1},
                   {"lmp_energy", 1},
                   {"lmp_loss_congestion", 1},
                   {"mu_vmin", 1},
                   {"mu_vmax", 1},
                   {"slack_p", 1},
                   {"slack_q", 1},
                   {"shed", 1}});
}
[[nodiscard]] OpfTable line_table()
{
  return OpfTable({{"scenario", 0},
                   {"stage", 0},
                   {"block", 0},
                   {"uid", 0},
                   {"p_from", 1},
                   {"q_from", 1},
                   {"p_to", 1},
                   {"q_to", 1},
                   {"s_from", 1},
                   {"s_to", 1},
                   {"rate", 1},
                   {"loss", 1},
                   {"flow_dc", 1},
                   {"mu_s_from", 1},
                   {"mu_s_to", 1}});
}
[[nodiscard]] OpfTable gen_table()
{
  // a unit is a generator or a switched capacitor bank: `element` says
  // which, `uid` is that element's uid
  return OpfTable({{"scenario", 0},
                   {"stage", 0},
                   {"block", 0},
                   {"element", 2},
                   {"uid", 0},
                   {"p_dc", 1},
                   {"p_ac", 1},
                   {"q_ac", 1},
                   {"redispatch", 1},
                   {"mu_pmin", 1},
                   {"mu_pmax", 1},
                   {"mu_qmin", 1},
                   {"mu_qmax", 1}});
}
[[nodiscard]] OpfTable binding_table()
{
  return OpfTable({{"scenario", 0},
                   {"stage", 0},
                   {"block", 0},
                   {"kind", 2},
                   {"element", 2},
                   {"uid", 0},
                   {"value", 1},
                   {"limit", 1},
                   {"multiplier", 1}});
}

/// What one block of the system becomes.
struct BlockCase
{
  const ScenarioLP* scenario {nullptr};
  const StageLP* stage {nullptr};
  const BlockLP* block {nullptr};
  acpf::Network net;
  acopf::OpfData data;
  std::vector<int> bus_uid;  ///< per OPF bus
  std::vector<AcOpfUnitKey> unit_key;  ///< per unit: element + uid
  std::vector<std::size_t> unit_gen;  ///< generator index per unit
  std::vector<int> branch_uid;  ///< line uid per branch
  std::vector<double> flow_dc;  ///< per branch
  std::vector<double> lmp_dc;  ///< per OPF bus [$/MWh]
  double cost_dc {0.0};  ///< Σ gcost·p of the units [$/h]
  double demand {0.0};
  double vre {0.0};
  double solar {0.0};
  double flow_load {0.0};
  double hour {0.0};
};

struct BlockOut
{
  acopf::Result r;
  std::string warm;
};

class AcOpfRunner
{
public:
  AcOpfRunner(SystemLP& system, AcOpfConfig cfg, AcCheckConfig chk)
      : m_sys_(system)
      , m_cfg_(std::move(cfg))
      , m_chk_(std::move(chk))
  {
    const auto& buses = m_sys_.elements<BusLP>();
    for (std::size_t i = 0; i < buses.size(); ++i) {
      m_by_uid_[buses[i].uid()] = static_cast<int>(i);
      m_by_name_[buses[i].bus().name] = static_cast<int>(i);
    }
    const auto& opts = m_sys_.options();
    m_opts_.method = m_cfg_.method;
    switch (m_cfg_.mode) {
      case AcOpfMode::cost:
        m_opts_.objective = acopf::Objective::cost;
        break;
      case AcOpfMode::redispatch:
        m_opts_.objective = acopf::Objective::redispatch;
        break;
      default:
        m_opts_.objective = acopf::Objective::validate;
        break;
    }
    m_opts_.lp_solver = std::string(m_sys_.linear_interface().solver_name());
    m_opts_.nlp_linear_solver = m_cfg_.nlp_linear_solver;
    m_opts_.tolerance = m_cfg_.tolerance;
    m_opts_.max_iterations = m_cfg_.max_iterations;
    m_opts_.nlp_max_iterations = m_cfg_.nlp_max_iterations;
    m_opts_.vmin = m_cfg_.vmin;
    m_opts_.vmax = m_cfg_.vmax;
    m_opts_.redispatch_premium = m_cfg_.redispatch_premium;
    m_opts_.load_shed = m_cfg_.load_shed;
    // The system VOLL: the global demand_fail_cost, else the largest
    // per-demand fcost (`PlanningOptionsLP::system_voll`).
    m_fail_cost_ = ac_opf_shed_cost(m_cfg_.load_shed, opts.system_voll());
    if (m_cfg_.load_shed
        && opts.system_voll() < PlanningOptionsLP::voll_fallback_price)
    {
      static WarnOnceFlag warned_shed_floor;
      warn_once(warned_shed_floor,
                "AC-OPF: ac_opf_load_shed with system VOLL = {} USD/MWh "
                "(demand_fail_cost and every Demand.fcost); load shedding is "
                "priced at the fallback price {} USD/MWh (VOLL absent or below "
                "1 USD/MWh)",
                opts.system_voll(),
                PlanningOptionsLP::voll_fallback_price);
    }
  }

  AcOpfStats run();

private:
  [[nodiscard]] int bus_of(const SingleId& id) const
  {
    if (const auto* u = std::get_if<Uid>(&id)) {
      const auto it = m_by_uid_.find(*u);
      return it == m_by_uid_.end() ? -1 : it->second;
    }
    const auto it = m_by_name_.find(std::get<Name>(id));
    return it == m_by_name_.end() ? -1 : it->second;
  }

  [[nodiscard]] std::optional<BlockCase> build(const ScenarioLP& scenario,
                                               const StageLP& stage,
                                               const BlockLP& block,
                                               const std::vector<double>& sol,
                                               const std::vector<double>& dual);
  [[nodiscard]] std::set<std::tuple<int, int, int>> select(
      const std::vector<BlockCase>& cases) const;
  BlockOut solve_one(const BlockCase& bc,
                     const BlockOut* neighbor,
                     const BlockOut* seed);
  void tables(const BlockCase& bc, const BlockOut& bo);

  SystemLP& m_sys_;
  AcOpfConfig m_cfg_;
  AcCheckConfig m_chk_;
  acopf::Options m_opts_;
  double m_fail_cost_ {1000.0};
  std::map<Uid, int> m_by_uid_;
  std::map<std::string, int> m_by_name_;
  std::mutex m_tab_mutex_;
  OpfTable m_block_ {block_table()};
  OpfTable m_bus_ {bus_table()};
  OpfTable m_line_ {line_table()};
  OpfTable m_gen_ {gen_table()};
  OpfTable m_bind_ {binding_table()};
};

std::optional<BlockCase> AcOpfRunner::build(const ScenarioLP& scenario,
                                            const StageLP& stage,
                                            const BlockLP& block,
                                            const std::vector<double>& sol,
                                            const std::vector<double>& dual)
{
  const auto& li = m_sys_.linear_interface();
  const auto suid = stage.uid();
  const auto bu = block.uid();
  const auto& buses = m_sys_.elements<BusLP>();
  const auto nb_all = buses.size();
  const auto at = [&](ColIndex c)
  { return sol[static_cast<std::size_t>(c.value_of())]; };
  BlockCase bc;
  bc.scenario = &scenario;
  bc.stage = &stage;
  bc.block = &block;
  // ---- branches (all buses first; the reference island below) ----
  struct Br
  {
    int a, b, uid;
    acpf::Branch br;
    double rate, flow;
  };
  std::vector<Br> brs;
  std::vector<double> p_inj(nb_all, 0.0);
  std::vector<double> q_cons(nb_all, 0.0);
  std::vector<double> b_sh(nb_all, 0.0);
  // the one planning → AC conversion (p.u. on 1 MVA), shared with the
  // AC check and gtopt-stability
  const auto net_ac =
      acpf::network_from_system(m_sys_,
                                stage,
                                {
                                    .s_base_mva = 1.0,
                                    .pu_base_mva = m_chk_.base_mva,
                                });
  const auto& lines = m_sys_.elements<LineLP>();
  for (const auto& lb : net_ac.branches) {
    const auto& line = lines[lb.line];
    const int a = lb.br.from;
    const int b = lb.br.to;
    const auto* terms = line.ac_terms(scenario, stage, bu);
    if (terms == nullptr || terms->empty()) {
      continue;
    }
    double built = opf_inf_v;
    if (const auto c = line.capacity_col_at(stage)) {
      built = at(*c);
    } else {
      built = line.capacity_at(stage);
    }
    if (!(built > 1e-6)) {
      continue;
    }
    // Phase shift [rad]: the fixed `phase_shift_deg`, or the solved
    // angle α of a controllable PST in this block.
    double shift_rad = 0.0;
    if (line.is_controllable_pst()) {
      const auto& acols = line.phase_shift_cols_at(scenario, stage);
      if (const auto it = acols.find(bu); it != acols.end()) {
        shift_rad = at(it->second) * std::numbers::pi / 180.0;
      }
    } else {
      shift_rad = line.param_phase_shift_deg(suid).value_or(0.0)
          * std::numbers::pi / 180.0;
    }
    double pa = 0.0;
    double pb = 0.0;
    for (const auto& [col, ca, cb] : *terms) {
      pa += ca * at(col);
      pb += cb * at(col);
    }
    p_inj[static_cast<std::size_t>(a)] -= pa;
    p_inj[static_cast<std::size_t>(b)] -= pb;
    double rate = line.line().smax.value_or(0.0);
    if (!(rate > 0.0)) {
      double r = std::max(line.param_tmax_ab(suid, bu).value_or(0.0),
                          line.param_tmax_ba(suid, bu).value_or(0.0));
      if (std::isfinite(built) && line.capacity_col_at(stage)) {
        r = built;
      }
      rate = r > 0.0 && r < LinearProblem::DblMax / 2 && r < li.infinity() / 2
          ? r
          : 0.0;
    }
    brs.push_back({
        .a = a,
        .b = b,
        .uid = static_cast<int>(line.uid()),
        .br =
            [&]
        {
          auto br = lb.br;
          br.shift = shift_rad;
          return br;
        }(),
        .rate = rate,
        .flow = 0.5 * (pb - pa),
    });
    if (rate > 0.0) {
      bc.flow_load += std::abs(0.5 * (pb - pa)) / rate;
    }
  }
  if (brs.empty()) {
    return std::nullopt;
  }
  // ---- demand Q ----
  for (const auto& dem : m_sys_.elements<DemandLP>()) {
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
    bc.demand += served;
    const double lmax = dem.block_lmax_at(scenario, stage, bu).value_or(0.0);
    const auto qload = dem.param_qload(suid, bu);
    double q = 0.0;
    if (qload && std::isfinite(*qload)) {
      q = lmax > 0.0 ? *qload * served / lmax : *qload;
    } else if (const auto& pf = dem.demand().power_factor) {
      q = reactive_ratio(*pf) * served;
    }
    q_cons[static_cast<std::size_t>(bi)] += q;
  }
  // ---- generators: OPF units ----
  struct U
  {
    int bus;
    AcOpfUnitKey key;
    std::size_t gen;
    acopf::Unit u;
  };
  std::vector<U> units;
  const auto& gens = m_sys_.elements<GeneratorLP>();
  for (std::size_t g = 0; g < gens.size(); ++g) {
    const auto& gen = gens[g].generator();
    const int bi = bus_of(gen.bus);
    if (bi < 0) {
      continue;
    }
    const auto& pc = gens[g].lookup_generation_cols(scenario, stage);
    const auto pit = pc.find(bu);
    if (pit == pc.end()) {
      continue;
    }
    const double p = at(pit->second);
    const double pmin = li.get_col_low()[pit->second];
    const double pmax = li.get_col_upp()[pit->second];
    const double c1 =
        gens[g].param_gcost(scenario.uid(), suid, bu).value_or(0.0);
    bc.cost_dc += c1 * p;
    const auto type = opf_lower(gen.type.value_or(""));
    const bool solar =
        type.contains("solar") || type == "pv" || type.contains("photovolt");
    if (solar || type.contains("wind") || type.contains("eolic")) {
      bc.vre += p;
    }
    if (solar) {
      bc.solar += p;
    }
    // Q: a voltage-regulating unit (`vset`) has [qmin, qmax], else
    // ±√(smax² − p²), else free.  A unit without `vset` but with a Q
    // range (`qmin` / `qmax`, no `power_factor`) is dispatchable in that
    // range with its voltage free in the bus band, as in MATPOWER /
    // PowerModels (it was held at Q = 0, silently
    // ignoring the range); a missing side is 0.  Any other unit is PQ:
    // Q at its power factor, else 0.
    double qmin = gen.qmin.value_or(opf_nan_v);
    double qmax = gen.qmax.value_or(opf_nan_v);
    const bool q_range = !gen.power_factor.has_value()
        && (gen.qmin.has_value() || gen.qmax.has_value())
        && gen.qmax.value_or(std::max(0.0, qmin))
            > gen.qmin.value_or(std::min(0.0, qmax));
    if (q_range && !gen.vset.has_value()) {
      qmin = gen.qmin.value_or(std::min(0.0, qmax));
      qmax = gen.qmax.value_or(std::max(0.0, qmin));
    } else if (gen.vset.has_value()) {
      const double cap = gen.smax
          ? std::sqrt(std::max((*gen.smax * *gen.smax) - (p * p), 0.0))
          : opf_inf_v;
      qmin = std::isnan(qmin) ? -cap : qmin;
      qmax = std::isnan(qmax) ? cap : qmax;
    } else {
      const double ratio =
          gen.power_factor ? reactive_ratio(*gen.power_factor) : 0.0;
      const double q = ratio != 0.0
          ? ratio * p
          : std::clamp(0.0,
                       std::isnan(qmin) ? -opf_inf_v : qmin,
                       std::isnan(qmax) ? opf_inf_v : qmax);
      qmin = q;
      qmax = q;
    }
    p_inj[static_cast<std::size_t>(bi)] -= p;  // the unit is not fixed
    units.push_back({
        .bus = bi,
        .key =
            {
                .element = AcOpfUnitElement::generator,
                .uid = static_cast<int>(gens[g].uid()),
            },
        .gen = g,
        .u =
            {
                .bus = bi,
                .pmin = std::isfinite(pmin) ? std::min(pmin, p) : p,
                .pmax = std::isfinite(pmax) && pmax < li.infinity() / 2
                    ? std::max(pmax, p)
                    : std::max(p, 0.0),
                .qmin = qmin,
                .qmax = qmax,
                .c1 = c1,
                .p0 = p,
            },
    });
  }
  // ---- shunts ----
  for (std::size_t i = 0; i < nb_all; ++i) {
    b_sh[i] += net_ac.b_shunt[i];
  }
  for (const auto& cap : m_sys_.elements<CapacitorLP>()) {
    if (!cap.is_active(stage)) {
      continue;
    }
    const int bi = bus_of(cap.capacitor().bus);
    if (bi < 0) {
      continue;
    }
    double size = 0.0;
    if (const auto col = cap.capacity_col_at(stage)) {
      size = at(*col);
    } else {
      size = cap.capacity_at(stage, 0.0);
    }
    const auto& cc = cap.capacitor();
    const double step = cc.q_step.value_or(size);
    if (!(std::abs(step) > 0.0) || !std::isfinite(step)) {
      continue;
    }
    // whole steps, as the AC check counts them
    const double total = std::floor((size / std::abs(step)) + 1e-9) * step;
    if (cc.switched.value_or(false)) {
      // a switched bank: a continuous reactive source within [0, total]
      // (Q, not b·V²: the relaxation of the steps)
      units.push_back({
          .bus = bi,
          .key =
              {
                  .element = AcOpfUnitElement::capacitor,
                  .uid = static_cast<int>(cap.uid()),
              },
          .gen = gens.size(),
          .u = {.bus = bi,
                .pmin = 0.0,
                .pmax = 0.0,
                .qmin = std::min(0.0, total),
                .qmax = std::max(0.0, total),
                .p0 = 0.0},
      });
    } else {
      b_sh[static_cast<std::size_t>(bi)] += total;
    }
  }
  // ---- reference and its island ----
  int ref = -1;
  for (std::size_t i = 0; i < nb_all && ref < 0; ++i) {
    if (buses[i].bus().reference_theta.has_value()) {
      ref = static_cast<int>(i);
    }
  }
  if (ref < 0) {
    double best = -1.0;
    for (const auto& u : units) {
      if (u.u.pmax > best) {
        best = u.u.pmax;
        ref = u.bus;
      }
    }
  }
  if (ref < 0) {
    return std::nullopt;
  }
  std::vector<std::vector<int>> adj(nb_all);
  for (const auto& b : brs) {
    adj[static_cast<std::size_t>(b.a)].push_back(b.b);
    adj[static_cast<std::size_t>(b.b)].push_back(b.a);
  }
  std::vector<int> idx(nb_all, -1);
  std::deque<int> q {ref};
  idx[static_cast<std::size_t>(ref)] = 0;
  std::vector<int> order {ref};
  while (!q.empty()) {
    const int i = q.front();
    q.pop_front();
    for (const int j : adj[static_cast<std::size_t>(i)]) {
      if (idx[static_cast<std::size_t>(j)] < 0) {
        idx[static_cast<std::size_t>(j)] = static_cast<int>(order.size());
        order.push_back(j);
        q.push_back(j);
      }
    }
  }
  // keep the bus order of the system for stable outputs
  std::ranges::sort(order);
  for (std::size_t k = 0; k < order.size(); ++k) {
    idx[static_cast<std::size_t>(order[k])] = static_cast<int>(k);
  }
  auto& net = bc.net;
  auto& d = bc.data;
  net.slack = idx[static_cast<std::size_t>(ref)];
  for (const int i : order) {
    const auto ui = static_cast<std::size_t>(i);
    net.s_load.emplace_back(-p_inj[ui], q_cons[ui]);
    net.b_shunt.push_back(b_sh[ui]);
    d.vmin.push_back(buses[ui].bus().vmin_pu.value_or(m_cfg_.vmin));
    d.vmax.push_back(buses[ui].bus().vmax_pu.value_or(m_cfg_.vmax));
    d.shed_cost.push_back(m_cfg_.load_shed ? m_fail_cost_ : 0.0);
    bc.bus_uid.push_back(static_cast<int>(buses[ui].uid()));
    // the LP's own price [$/MWh]
    double lmp = opf_nan_v;
    const auto& rows = buses[ui].balance_rows_at(scenario, stage);
    if (const auto rit = rows.find(bu); rit != rows.end() && !dual.empty()) {
      const double cf = CostHelper::cost_factor(scenario, stage, block);
      // get_row_dual is already in objective units: ÷ the cost factor
      lmp = cf > 0.0
          ? dual[static_cast<std::size_t>(rit->second.value_of())] / cf
          : opf_nan_v;
    }
    bc.lmp_dc.push_back(lmp);
  }
  for (const auto& b : brs) {
    const int a = idx[static_cast<std::size_t>(b.a)];
    const int t = idx[static_cast<std::size_t>(b.b)];
    if (a < 0 || t < 0) {
      continue;
    }
    auto br = b.br;
    br.from = a;
    br.to = t;
    net.branches.push_back(br);
    d.rate.push_back(b.rate);
    bc.branch_uid.push_back(b.uid);
    bc.flow_dc.push_back(b.flow);
  }
  for (const auto& u : units) {
    const int i = idx[static_cast<std::size_t>(u.bus)];
    if (i < 0) {
      continue;
    }
    auto uu = u.u;
    uu.bus = i;
    d.units.push_back(uu);
    bc.unit_key.push_back(u.key);
    bc.unit_gen.push_back(u.gen);
  }
  bc.hour = 0.0;
  return bc;
}

std::set<std::tuple<int, int, int>> AcOpfRunner::select(
    const std::vector<BlockCase>& cases) const
{
  std::set<std::tuple<int, int, int>> pick;
  const auto key = [](const BlockCase& c)
  {
    return std::tuple {static_cast<int>(c.scenario->uid()),
                       static_cast<int>(c.stage->uid()),
                       static_cast<int>(c.block->uid())};
  };
  if (m_cfg_.all_blocks) {
    for (const auto& c : cases) {
      pick.insert(key(c));
    }
    return pick;
  }
  std::map<std::pair<int, int>, std::vector<const BlockCase*>> groups;
  bool has_solar = false;
  for (const auto& c : cases) {
    has_solar = has_solar || c.solar > 0.0;
    const auto g = m_chk_.scope == AcSelectionScope::global
        ? std::pair {0, 0}
        : std::pair {static_cast<int>(c.scenario->uid()),
                     static_cast<int>(c.stage->uid())};
    groups[g].push_back(&c);
  }
  using enum AcBlockSelector;
  for (auto& [g, members] : groups) {
    std::ignore = g;
    for (const auto sel : m_chk_.selectors) {
      if (sel == uids) {
        for (const auto* m : members) {
          if (std::ranges::contains(m_chk_.block_uids,
                                    static_cast<int>(m->block->uid())))
          {
            pick.insert(key(*m));
          }
        }
        continue;
      }
      if (sel == hours) {
        continue;  // needs the block clock: covered by the AC check
      }
      const auto metric = [&](const BlockCase* m)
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
      auto v = members;
      std::ranges::stable_sort(v,
                               [&](const BlockCase* a, const BlockCase* b)
                               {
                                 const double ma = metric(a);
                                 const double mb = metric(b);
                                 if (ma != mb) {
                                   return lowest ? ma < mb : ma > mb;
                                 }
                                 return key(*a) < key(*b);
                               });
      const auto k = std::min(
          v.size(), static_cast<std::size_t>(m_chk_.blocks_per_selector));
      for (std::size_t r = 0; r < k; ++r) {
        pick.insert(key(*v[r]));
      }
    }
  }
  return pick;
}

BlockOut AcOpfRunner::solve_one(const BlockCase& bc,
                                const BlockOut* neighbor,
                                const BlockOut* seed)
{
  BlockOut bo;
  const AcOpfWarmCache::Key key {static_cast<int>(bc.scenario->uid()),
                                 static_cast<int>(bc.stage->uid()),
                                 static_cast<int>(bc.block->uid())};
  auto& cache = AcOpfWarmCache::of(static_cast<int>(m_sys_.scene().uid()),
                                   static_cast<int>(m_sys_.phase().uid()));
  const auto sig = acopf::signature(bc.net, bc.data, m_opts_);
  std::optional<acopf::WarmStart> start;
  std::vector<acpf::Complex> pf_v;
  const auto w = m_cfg_.warm;
  using enum AcOpfWarm;
  if (w == previous_iteration || w == automatic) {
    start = cache.fetch(key, bc.bus_uid, bc.unit_key, sig);
    bo.warm = start ? "previous_iteration" : "";
  }
  if (!start && (w == scenario || w == automatic) && seed != nullptr
      && seed->r.status == acopf::Status::optimal)
  {
    start = seed->r.warm_out;
    start->signature = seed->r.warm_out.signature;
    bo.warm = "scenario";
  }
  if (!start && (w == neighbor_block || w == automatic) && neighbor != nullptr
      && neighbor->r.status == acopf::Status::optimal)
  {
    start = neighbor->r.warm_out;
    bo.warm = "neighbor_block";
  }
  if (!start && (w == power_flow || w == automatic)) {
    // the NR power flow of the dispatch (units at P⁰)
    auto net = bc.net;
    for (const auto& u : bc.data.units) {
      net.s_load[static_cast<std::size_t>(u.bus)] -= acpf::Complex {u.p0, 0.0};
    }
    net.v_set.assign(net.s_load.size(), opf_nan_v);
    for (const auto& u : bc.data.units) {
      if (u.qmax > u.qmin) {
        net.v_set[static_cast<std::size_t>(u.bus)] = 1.0;
      }
    }
    const auto pf = acpf::solve(net, {.method = acpf::Method::newton});
    if (pf.converged) {
      pf_v = pf.v;
      start = acopf::WarmStart {};
      start->v = pf_v;
      bo.warm = "power_flow";
    }
  }
  if (start && bo.warm.empty()) {
    bo.warm = "cache";
  }
  if (!start) {
    bo.warm = "none";
  }
  bo.r = acopf::solve(bc.net, bc.data, m_opts_, start ? &*start : nullptr);
  if (bo.r.status == acopf::Status::optimal
      || bo.r.status == acopf::Status::infeasible)
  {
    cache.store(key, bo.r, bc.bus_uid, bc.unit_key, sig);
  }
  return bo;
}

void AcOpfRunner::tables(const BlockCase& bc, const BlockOut& bo)
{
  const auto& r = bo.r;
  const int su = static_cast<int>(bc.scenario->uid());
  const int tu = static_cast<int>(bc.stage->uid());
  const int bu = static_cast<int>(bc.block->uid());
  OpfTable blk = block_table();
  OpfTable bus = bus_table();
  OpfTable line = line_table();
  OpfTable gen = gen_table();
  OpfTable bind = binding_table();
  double slack_p = 0.0;
  double slack_q = 0.0;
  double shed = 0.0;
  for (std::size_t i = 0; i < r.slack_p.size(); ++i) {
    slack_p += std::abs(r.slack_p[i]);
    slack_q += std::abs(r.slack_q[i]);
    shed += r.shed[i];
  }
  blk.row({su,
           tu,
           bu,
           std::string(acopf::to_string(r.status)),
           std::string(acopf::to_string(r.method)),
           r.solver,
           r.objective,
           r.cost,
           bc.cost_dc,
           r.cost - bc.cost_dc,
           r.redispatch,
           r.redispatch_cost,
           slack_p,
           slack_q,
           shed,
           r.max_mismatch,
           static_cast<int>(r.binding.size()),
           r.iterations,
           static_cast<int>(r.lp_iterations),
           r.seconds,
           bo.warm,
           static_cast<int>(r.fallback)});
  const auto pick = [](const std::vector<double>& v, std::size_t i)
  { return i < v.size() ? v[i] : opf_nan_v; };
  for (std::size_t i = 0; i < bc.bus_uid.size() && i < r.vm.size(); ++i) {
    const double lp = pick(r.lmp_p, i);
    const double le = pick(r.lmp_energy, i);
    bus.row({su,
             tu,
             bu,
             bc.bus_uid[i],
             r.vm[i],
             r.va[i],
             lp,
             pick(r.lmp_q, i),
             bc.lmp_dc[i],
             le,
             lp - le,
             pick(r.mu_vmin, i),
             pick(r.mu_vmax, i),
             pick(r.slack_p, i),
             pick(r.slack_q, i),
             pick(r.shed, i)});
  }
  for (std::size_t l = 0; l < bc.branch_uid.size() && l < r.s_from.size(); ++l)
  {
    const auto sf = r.s_from[l];
    const auto st = r.s_to[l];
    line.row({su,
              tu,
              bu,
              bc.branch_uid[l],
              sf.real(),
              sf.imag(),
              st.real(),
              st.imag(),
              std::abs(sf),
              std::abs(st),
              pick(bc.data.rate, l),
              sf.real() + st.real(),
              bc.flow_dc[l],
              pick(r.mu_s_from, l),
              pick(r.mu_s_to, l)});
  }
  for (std::size_t k = 0; k < bc.unit_key.size() && k < r.pg.size(); ++k) {
    gen.row({su,
             tu,
             bu,
             std::string(to_string(bc.unit_key[k].element)),
             bc.unit_key[k].uid,
             bc.data.units[k].p0,
             r.pg[k],
             r.qg[k],
             pick(r.redispatch_unit, k),
             pick(r.mu_pmin, k),
             pick(r.mu_pmax, k),
             pick(r.mu_qmin, k),
             pick(r.mu_qmax, k)});
  }
  using K = acopf::Binding::Kind;
  for (const auto& b : r.binding) {
    const auto ui = static_cast<std::size_t>(b.index);
    int uid = -1;
    std::string element;
    switch (b.kind) {
      case K::vmin:
      case K::vmax:
        element = "bus";
        uid = ui < bc.bus_uid.size() ? bc.bus_uid[ui] : -1;
        break;
      case K::pmin:
      case K::pmax:
      case K::qmin:
      case K::qmax:
        if (ui < bc.unit_key.size()) {
          element = to_string(bc.unit_key[ui].element);
          uid = bc.unit_key[ui].uid;
        }
        break;
      default:
        element = "line";
        uid = ui < bc.branch_uid.size() ? bc.branch_uid[ui] : -1;
        break;
    }
    bind.row({su,
              tu,
              bu,
              std::string(acopf::to_string(b.kind)),
              std::move(element),
              uid,
              b.value,
              b.limit,
              b.multiplier});
  }
  const std::scoped_lock lock(m_tab_mutex_);
  m_block_.merge(std::move(blk));
  m_bus_.merge(std::move(bus));
  m_line_.merge(std::move(line));
  m_gen_.merge(std::move(gen));
  m_bind_.merge(std::move(bind));
}

AcOpfStats AcOpfRunner::run()
{
  AcOpfStats st;
  const auto t0 = std::chrono::steady_clock::now();
  auto& li = m_sys_.linear_interface();
  const auto view = li.get_col_sol();
  std::vector<double> sol(view.size());
  for (std::size_t i = 0; i < sol.size(); ++i) {
    sol[i] = view[ColIndex {static_cast<int>(i)}];
  }
  std::vector<double> dual;
  if (const auto dv = li.get_row_dual(); !dv.empty()) {
    dual.resize(dv.size());
    for (std::size_t i = 0; i < dual.size(); ++i) {
      dual[i] = dv[RowIndex {static_cast<int>(i)}];
    }
  }
  std::vector<BlockCase> cases;
  for (const auto& scenario : m_sys_.scene().scenarios()) {
    for (const auto& stage : m_sys_.phase().stages()) {
      for (const auto& block : stage.blocks()) {
        if (auto bc = build(scenario, stage, block, sol, dual)) {
          cases.push_back(std::move(*bc));
        }
      }
    }
  }
  if (cases.empty()) {
    SPDLOG_WARN("AC-OPF: no AC network (lines with a reactance): skipped");
    return st;
  }
  const auto pick = select(cases);
  // tasks: per (scenario, stage), by net load, chunked like the AC check;
  // the first scenario first (it seeds the others' `scenario` starts)
  std::map<std::pair<int, int>, std::vector<std::size_t>> groups;
  for (std::size_t c = 0; c < cases.size(); ++c) {
    const auto& bc = cases[c];
    if (pick.contains({static_cast<int>(bc.scenario->uid()),
                       static_cast<int>(bc.stage->uid()),
                       static_cast<int>(bc.block->uid())}))
    {
      groups[{static_cast<int>(bc.scenario->uid()),
              static_cast<int>(bc.stage->uid())}]
          .push_back(c);
    }
  }
  std::vector<BlockOut> outs(cases.size());
  std::vector<std::vector<std::size_t>> tasks_seed;
  std::vector<std::vector<std::size_t>> tasks_rest;
  const int seed_su =
      static_cast<int>(m_sys_.scene().scenarios().front().uid());
  for (auto& [g, members] : groups) {
    std::ranges::stable_sort(members,
                             [&](std::size_t a, std::size_t b)
                             {
                               const double la = cases[a].demand - cases[a].vre;
                               const double lb = cases[b].demand - cases[b].vre;
                               return la < lb;
                             });
    std::size_t k = members.size();
    if (m_chk_.chunk_mode == AcChunkMode::per_block) {
      k = 1;
    } else if (m_chk_.chunk_mode == AcChunkMode::chunked) {
      k = m_chk_.chunk_size > 0
          ? static_cast<std::size_t>(m_chk_.chunk_size)
          : static_cast<std::size_t>(
                std::ceil(std::sqrt(static_cast<double>(members.size()))));
    }
    k = std::max<std::size_t>(k, 1);
    for (std::size_t lo = 0; lo < members.size(); lo += k) {
      std::vector<std::size_t> t(
          members.begin() + static_cast<std::ptrdiff_t>(lo),
          members.begin()
              + static_cast<std::ptrdiff_t>(std::min(lo + k, members.size())));
      (g.first == seed_su ? tasks_seed : tasks_rest).push_back(std::move(t));
    }
  }
  // the seed scenario's result of a (stage, block)
  std::map<std::pair<int, int>, std::size_t> seed_of;
  const auto run_task = [&](const std::vector<std::size_t>& t)
  {
    const BlockOut* prev = nullptr;
    for (const auto c : t) {
      const auto& bc = cases[c];
      const BlockOut* seed = nullptr;
      if (static_cast<int>(bc.scenario->uid()) != seed_su) {
        if (const auto it = seed_of.find({static_cast<int>(bc.stage->uid()),
                                          static_cast<int>(bc.block->uid())});
            it != seed_of.end())
        {
          seed = &outs[it->second];
        }
      }
      outs[c] = solve_one(bc, prev, seed);
      tables(bc, outs[c]);
      prev = &outs[c];
    }
  };
  const auto run_all = [&](const std::vector<std::vector<std::size_t>>& ts)
  {
    if (m_chk_.threads == 1 || ts.size() <= 1) {
      for (const auto& t : ts) {
        run_task(t);
      }
      return;
    }
    const double factor = m_chk_.threads > 1
        ? static_cast<double>(m_chk_.threads)
            / static_cast<double>(std::max(physical_concurrency(), 1U))
        : 2.0;
    auto pool =
        make_solver_work_pool(factor,
                              0.0,
                              std::chrono::milliseconds(50),
                              m_sys_.options().sddp_pool_memory_limit_mb(),
                              "AC-OPF pool");
    std::vector<std::future<void>> futures;
    futures.reserve(ts.size());
    for (const auto& t : ts) {
      futures.push_back(
          submit_or_run_inline(*pool, [&run_task, &t] { run_task(t); }));
    }
    get_all_futures(futures);
  };
  run_all(tasks_seed);
  for (const auto& [g, members] : groups) {
    if (g.first == seed_su) {
      for (const auto c : members) {
        seed_of[{static_cast<int>(cases[c].stage->uid()),
                 static_cast<int>(cases[c].block->uid())}] = c;
      }
    }
  }
  run_all(tasks_rest);
  // ---- stats ----
  for (std::size_t c = 0; c < cases.size(); ++c) {
    const auto& bc = cases[c];
    if (!pick.contains({static_cast<int>(bc.scenario->uid()),
                        static_cast<int>(bc.stage->uid()),
                        static_cast<int>(bc.block->uid())}))
    {
      continue;
    }
    const auto& r = outs[c].r;
    const double dur = bc.block->duration();
    ++st.blocks;
    st.optimal += r.status == acopf::Status::optimal ? 1 : 0;
    st.infeasible += r.status == acopf::Status::infeasible ? 1 : 0;
    st.failed += r.status != acopf::Status::optimal
            && r.status != acopf::Status::infeasible
        ? 1
        : 0;
    st.warm += outs[c].warm != "none" ? 1 : 0;
    st.fallbacks += r.fallback ? 1 : 0;
    st.iterations = gtopt::add_sat(st.iterations, r.iterations);
    st.cost_dc += bc.cost_dc * dur;
    if (std::isfinite(r.cost)) {
      st.cost_ac += r.cost * dur;
    }
    st.redispatch_mwh += r.redispatch * dur;
    for (const double s : r.slack_p) {
      st.slack_mwh += std::abs(s) * dur;
    }
  }
  st.seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
          .count();
  // ---- outputs ----
  const auto dir =
      std::filesystem::path(m_sys_.options().output_directory()) / "AcOpf";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  const auto format = m_sys_.options().output_format();
  const auto compression = m_sys_.options().output_compression();
  const auto tag =
      std::format("s{}_p{}", m_sys_.scene().uid(), m_sys_.phase().uid());
  const std::array<std::pair<const char*, const OpfTable*>, 5> files {{
      {"block", &m_block_},
      {"bus", &m_bus_},
      {"line", &m_line_},
      {"generator", &m_gen_},
      {"binding", &m_bind_},
  }};
  for (const auto& [stem, tab] : files) {
    if (!tab->write(dir / std::format("{}_{}", stem, tag), format, compression))
    {
      SPDLOG_WARN("AC-OPF: cannot write {}/{}_{}", dir.string(), stem, tag);
    }
  }
  return st;
}

}  // namespace

std::expected<AcOpfStats, Error> ac_opf_refine(
    SystemLP& system, const SolverOptions& /*solver_options*/)
{
  const auto& opts = system.options();
  AcOpfConfig cfg;
  AcCheckConfig chk;
  try {
    cfg = AcOpfConfig::from(opts.model_options());
    if (cfg.mode == AcOpfMode::off) {
      return AcOpfStats {};
    }
    chk = AcCheckConfig::from(opts.model_options());
  } catch (const std::invalid_argument& e) {
    return std::unexpected(Error {
        .code = ErrorCode::InvalidInput,
        .message = e.what(),
    });
  }
  if (opts.use_lindistflow() || opts.use_single_bus()) {
    SPDLOG_WARN(
        "AC-OPF: ac_opf_mode needs the DC (Kirchhoff) network model "
        "(skipped)");
    return AcOpfStats {};
  }
  system.rebuild_collections_if_needed();
  AcOpfRunner runner(system, cfg, chk);
  const auto st = runner.run();
  const double gap = st.cost_ac - st.cost_dc;
  SPDLOG_INFO(
      "AC-OPF ({}, {}): {} block(s): {} optimal, {} AC-infeasible (slack "
      "{:.4f} MWh), {} failed; cost AC {:.6g} vs DC {:.6g} ({:+.4g}, "
      "{:+.3f}%); redispatch {:.4f} MWh; {} warm start(s), {} fallback(s); "
      "{:.2f} s",
      cfg.mode == AcOpfMode::cost
          ? "cost"
          : (cfg.mode == AcOpfMode::redispatch ? "redispatch" : "validate"),
      acopf::to_string(cfg.method),
      st.blocks,
      st.optimal,
      st.infeasible,
      st.slack_mwh,
      st.failed,
      st.cost_ac,
      st.cost_dc,
      gap,
      st.cost_dc != 0.0 ? 100.0 * gap / std::abs(st.cost_dc) : 0.0,
      st.redispatch_mwh,
      st.warm,
      st.fallbacks,
      st.seconds);
  return st;
}

}  // namespace gtopt
