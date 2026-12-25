/**
 * @file      contingency_check.cpp
 * @brief     Preventive branch N-1 / N-k screening (LODF, lazy rows)
 * @date      Thu Dec  3 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <expected>
#include <filesystem>
#include <format>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/bus_lp.hpp>
#include <gtopt/contingency_check.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/ptdf_lodf.hpp>
#include <gtopt/std_compat.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

namespace
{

constexpr double kContingencyInf = std::numeric_limits<double>::infinity();

/// Signed A→B flow of a line in one block as (column, coefficient)
/// terms: the signed column (tangent mode), else `flowp − flown` (or
/// their segment sums in `piecewise_direct`).  Empty when the line has
/// no flow column in the block (out of service).
[[nodiscard]] std::vector<std::pair<ColIndex, double>> ctg_flow_terms(
    const LineLP& line,
    const ScenarioLP& scenario,
    const StageLP& stage,
    BlockUid buid)
{
  std::vector<std::pair<ColIndex, double>> terms;
  if (const auto& fs = line.flows_cols_at(scenario, stage); fs.contains(buid)) {
    terms.emplace_back(fs.at(buid), 1.0);
    return terms;
  }
  const auto add_dir = [&](const auto& cols, const auto& seg_cols, double sgn)
  {
    if (const auto it = cols.find(buid); it != cols.end()) {
      terms.emplace_back(it->second, sgn);
    } else if (const auto sit = seg_cols.find(buid); sit != seg_cols.end()) {
      for (const auto& c : sit->second) {
        terms.emplace_back(c, sgn);
      }
    }
  };
  add_dir(line.flowp_cols_at(scenario, stage),
          line.flowp_seg_cols_at(scenario, stage),
          1.0);
  add_dir(line.flown_cols_at(scenario, stage),
          line.flown_seg_cols_at(scenario, stage),
          -1.0);
  return terms;
}

/// One resolved contingency: the line indices that trip together.
struct CtgItem
{
  Uid uid {unknown_uid};
  std::string name {};
  std::vector<std::size_t> lines {};
  std::vector<std::size_t>
      gens {};  ///< indices into SystemLP::elements<GeneratorLP>()
  ContingencyRating rating {ContingencyRating::ste};
  double penalty {0.0};
  const Active* active {nullptr};  ///< nullptr = always active
  /// `Contingency.monitored` as line indices (sorted); unset = every
  /// line with `Line.monitored`.
  std::optional<std::vector<std::size_t>> monitored {};
};

/// Which rating gave a post-contingency limit.
enum class RatingSource : std::uint8_t
{
  ste,
  lte,
  normal,
  none,
};

[[nodiscard]] std::string_view source_name(RatingSource s) noexcept
{
  switch (s) {
    case RatingSource::ste:
      return "ste";
    case RatingSource::lte:
      return "lte";
    case RatingSource::normal:
      return "normal";
    case RatingSource::none:
      break;
  }
  return "none";
}

struct CheckLimit
{
  double ab {kContingencyInf};
  double ba {kContingencyInf};
  RatingSource src_ab {RatingSource::none};
  RatingSource src_ba {RatingSource::none};

  [[nodiscard]] bool finite() const noexcept
  {
    return std::isfinite(ab) || std::isfinite(ba);
  }
};

/// The factorised DC topology of the in-service AC branches of a stage.
struct Topology
{
  std::unique_ptr<ptdf::PtdfNetwork> net {};
  std::vector<int> branch_of_line {};  ///< line idx -> branch (-1: none)
  /// Bus idx -> root of its tie component, the bus the network knows.
  std::vector<int> bus_root {};
  /// `report` mode: a series-compensated (negative reactance) branch in
  /// service, which the LODF screening does not support (#1129).  The
  /// topology has no `net` then and its blocks are not screened.
  std::string compensated_line {};
};

/// Key of one checked pair (scenario, stage, block, contingency, line).
using PairKey = std::tuple<Uid, Uid, Uid, std::size_t, std::size_t>;

struct AddedRow
{
  RowIndex row {};
  std::optional<ColIndex> slack_up {};
  std::optional<ColIndex> slack_dn {};
  const ScenarioLP* scenario {nullptr};
  const StageLP* stage {nullptr};
  const BlockLP* block {nullptr};
  std::size_t ctg {};
  std::size_t line {};
  CheckLimit limit {};
  std::vector<std::pair<ColIndex, double>> terms {};
  int round {0};
};

struct Violation
{
  const ScenarioLP* scenario {nullptr};
  const StageLP* stage {nullptr};
  const BlockLP* block {nullptr};
  std::size_t ctg {};
  std::size_t line {};
  double pre {0.0};
  double post {0.0};
  double excess {0.0};  ///< MW above the limit (> tolerance)
  CheckLimit limit {};
  std::shared_ptr<const ptdf::Glodf> glodf {};
  int branch {-1};
  /// line index of each `glodf->outaged` branch (same order)
  std::vector<std::size_t> og_line {};
};

struct RoundLog
{
  int round {0};
  int violations {0};
  int rows_added {0};
  double max_violation {0.0};
  double obj {0.0};
  double seconds {0.0};
};

class Screener
{
public:
  Screener(SystemLP& system, const ContingencyConfig& cfg)
      : m_system_(system)
      , m_cfg_(cfg)
  {
  }

  /// Resolve lines, buses and the contingency list.
  [[nodiscard]] std::expected<void, Error> prepare();

  /// Check every (scenario, stage, block, contingency, monitored line)
  /// at the current LP solution.  `full_pairs` (screening = full, first
  /// round): every checked pair is returned, not only violations.
  [[nodiscard]] std::expected<std::vector<Violation>, Error> check(
      bool full_pairs);

  /// Add rows for the selected violations; returns the count.
  int add_rows(std::vector<Violation>& viol, int round, bool take_all);

  void write_report(const std::vector<RoundLog>& rounds,
                    const std::vector<Violation>& residual,
                    const ContingencyStats& stats) const;

  [[nodiscard]] int num_contingencies() const noexcept
  {
    return static_cast<int>(m_ctg_.size());
  }
  [[nodiscard]] int num_monitored() const noexcept
  {
    return static_cast<int>(std::ranges::count(m_monitored_flag_, true));
  }
  [[nodiscard]] int num_topologies() const noexcept
  {
    return static_cast<int>(m_topo_.size());
  }
  [[nodiscard]] int islanding_skipped() const noexcept
  {
    return static_cast<int>(m_islanding_.size());
  }
  /// Blocks left unscreened in `report` mode: their topology has a
  /// series-compensated branch (#1129).
  [[nodiscard]] int unscreened_blocks() const noexcept
  {
    return static_cast<int>(m_unscreened_.size());
  }
  [[nodiscard]] const std::map<std::string, int>& rating_counts() const noexcept
  {
    return m_rating_counts_;
  }

private:
  [[nodiscard]] CheckLimit limit_of(std::size_t li,
                                    ContingencyRating rating,
                                    const ScenarioLP& scenario,
                                    const StageLP& stage,
                                    BlockUid buid) const;
  [[nodiscard]] static bool ctg_active(const CtgItem& c, const StageLP& stage);
  [[nodiscard]] std::expected<Topology*, Error> topology(
      const ScenarioLP& scenario, const StageLP& stage, BlockUid buid);
  [[nodiscard]] std::string ctg_lines(std::size_t c) const;

  // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members)
  // a short-lived helper of `contingency_refine`, never outlives either
  SystemLP& m_system_;
  const ContingencyConfig& m_cfg_;
  // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)
  std::vector<const LineLP*> m_lines_ {};
  std::vector<int> m_bus_a_ {};
  std::vector<int> m_bus_b_ {};
  std::vector<bool> m_monitored_flag_ {};
  std::vector<int> m_gen_bus_ {};
  int m_num_buses_ {0};
  std::vector<int> m_pref_refs_ {};
  std::vector<CtgItem> m_ctg_ {};
  std::map<std::pair<Uid, std::vector<std::uint8_t>>, Topology> m_topo_ {};
  std::map<PairKey, AddedRow> m_rows_ {};
  std::set<std::pair<Uid, std::size_t>> m_islanding_ {};
  std::set<std::tuple<Uid, Uid, Uid>> m_unscreened_ {};
  std::map<std::string, int> m_rating_counts_ {};
  std::set<std::string> m_warned_ {};
};

std::expected<void, Error> Screener::prepare()
{
  const auto& opts = m_system_.options();
  const auto& lines = m_system_.elements<LineLP>();
  const auto& buses = m_system_.elements<BusLP>();
  m_num_buses_ = static_cast<int>(buses.size());
  for (const auto& [bi, bus] : gtopt::compat::enumerate(buses)) {
    if (bus.reference_theta()) {
      m_pref_refs_.push_back(static_cast<int>(bi));
    }
  }
  m_lines_.reserve(lines.size());
  for (const auto& line : lines) {
    m_lines_.push_back(&line);
    int a = -1;
    int b = -1;
    try {
      a = static_cast<int>(m_system_.element_index(line.bus_a_sid()));
      b = static_cast<int>(m_system_.element_index(line.bus_b_sid()));
    } catch (const std::out_of_range&) {
      a = b = -1;
    }
    m_bus_a_.push_back(a);
    m_bus_b_.push_back(b);
    m_monitored_flag_.push_back(line.line().monitored.value_or(true));
  }

  const auto by_sid = [&](const SingleId& sid) -> std::optional<std::size_t>
  {
    for (std::size_t i = 0; i < m_lines_.size(); ++i) {
      const auto& l = m_lines_[i]->line();
      if (std::holds_alternative<Uid>(sid) ? l.uid == std::get<Uid>(sid)
                                           : l.name == std::get<Name>(sid))
      {
        return i;
      }
    }
    return std::nullopt;
  };
  // the kind of a line on the first stage of the phase (a contingency
  // must be an AC branch: DC links are injections, ties have no LODF)
  const auto& first_stage = m_system_.phase().stages().front();
  const auto kind_of = [&](std::size_t li)
  {
    const auto& l = *m_lines_[li];
    if (l.is_loop()) {
      return LineKvlKind::dc;
    }
    return l.kvl_kind(first_stage.uid(), opts);
  };

  const auto& gens = m_system_.elements<GeneratorLP>();
  m_gen_bus_.assign(gens.size(), -1);
  for (const auto& [gi, g] : gtopt::compat::enumerate(gens)) {
    try {
      m_gen_bus_[gi] = static_cast<int>(m_system_.element_index(g.bus_sid()));
    } catch (const std::out_of_range&) {
      m_gen_bus_[gi] = -1;
    }
  }
  const auto gen_by_sid = [&](const SingleId& sid) -> std::optional<std::size_t>
  {
    for (std::size_t i = 0; i < gens.size(); ++i) {
      const auto& g = gens[i].generator();
      if (std::holds_alternative<Uid>(sid) ? g.uid == std::get<Uid>(sid)
                                           : g.name == std::get<Name>(sid))
      {
        return i;
      }
    }
    return std::nullopt;
  };

  Uid max_uid = 0;
  std::set<std::size_t> single;
  std::set<std::size_t> single_gen;
  for (const auto& c : m_system_.system().contingency_array) {
    max_uid = std::max(max_uid, c.uid);
    if (!c.generators.empty() && m_cfg_.mode == ContingencyMode::preventive) {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message =
              std::format("Contingency '{}': generator outages require "
                          "contingency_mode = 'corrective' (or 'report')",
                          c.name),
      });
    }
    if (c.active && std::holds_alternative<FileSched>(*c.active)) {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = std::format(
              "Contingency '{}': a file-backed 'active' schedule is not "
              "supported; give a scalar or one value per stage",
              c.name),
      });
    }
    CtgItem item {
        .uid = c.uid,
        .name = c.name,
        .rating = m_cfg_.rating,
        .penalty = c.penalty.value_or(m_cfg_.penalty),
        .active = c.active ? &*c.active : nullptr,
    };
    if (c.rating && !parse_rating(*c.rating, item.rating)) {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = std::format(
              "Contingency '{}': rating must be normal, lte or ste", c.name),
      });
    }
    for (const auto& sid : c.lines) {
      const auto li = by_sid(sid);
      if (!li) {
        return std::unexpected(Error {
            .code = ErrorCode::InvalidInput,
            .message =
                std::format("Contingency '{}': unknown line {}",
                            c.name,
                            std::holds_alternative<Uid>(sid)
                                ? std::format("uid {}", std::get<Uid>(sid))
                                : std::get<Name>(sid)),
        });
      }
      const auto kind = kind_of(*li);
      if (kind != LineKvlKind::ac) {
        return std::unexpected(Error {
            .code = ErrorCode::InvalidInput,
            .message = std::format(
                "Contingency '{}': line '{}' is a {} (no reactance "
                "susceptance); only AC branches can be outaged through "
                "LODF",
                c.name,
                m_lines_[*li]->line().name,
                kind == LineKvlKind::tie ? "zero-impedance tie" : "DC link"),
        });
      }
      if (std::ranges::find(item.lines, *li) == item.lines.end()) {
        item.lines.push_back(*li);
      }
    }
    for (const auto& sid : c.generators) {
      const auto gi = gen_by_sid(sid);
      if (!gi || m_gen_bus_[*gi] < 0) {
        return std::unexpected(Error {
            .code = ErrorCode::InvalidInput,
            .message = std::format(
                "Contingency '{}': unknown or unmapped generator {}",
                c.name,
                std::holds_alternative<Uid>(sid)
                    ? std::format("uid {}", std::get<Uid>(sid))
                    : std::get<Name>(sid)),
        });
      }
      if (std::ranges::find(item.gens, *gi) == item.gens.end()) {
        item.gens.push_back(*gi);
      }
    }
    if (item.lines.empty() && item.gens.empty()) {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = std::format(
              "Contingency '{}': both 'lines' and 'generators' are empty",
              c.name),
      });
    }
    if (item.gens.size() == 1) {
      single_gen.insert(item.gens.front());
    }
    if (c.monitored.has_value()) {
      std::vector<std::size_t> mon;
      const auto listed = c.monitored.value_or(Array<SingleId> {});
      for (const auto& sid : listed) {
        const auto li = by_sid(sid);
        if (!li) {
          return std::unexpected(Error {
              .code = ErrorCode::InvalidInput,
              .message =
                  std::format("Contingency '{}': unknown monitored line {}",
                              c.name,
                              std::holds_alternative<Uid>(sid)
                                  ? std::format("uid {}", std::get<Uid>(sid))
                                  : std::get<Name>(sid)),
          });
        }
        mon.push_back(*li);
      }
      std::ranges::sort(mon);
      const auto [first, last] = std::ranges::unique(mon);
      mon.erase(first, last);
      item.monitored = std::move(mon);
    }
    if (item.lines.size() == 1) {
      single.insert(item.lines.front());
    }
    m_ctg_.push_back(std::move(item));
  }
  if (m_cfg_.auto_list == ContingencyAuto::lines
      || m_cfg_.auto_list == ContingencyAuto::all)
  {
    for (std::size_t li = 0; li < m_lines_.size(); ++li) {
      if (single.contains(li) || kind_of(li) != LineKvlKind::ac) {
        continue;
      }
      const double kv =
          m_lines_[li]->param_voltage(first_stage.uid()).value_or(0.0);
      if (m_cfg_.min_kv > 0.0 && kv < m_cfg_.min_kv) {
        continue;
      }
      m_ctg_.push_back(CtgItem {
          .uid = ++max_uid,
          .name = std::format("N-1 {}", m_lines_[li]->line().name),
          .lines = {li},
          .rating = m_cfg_.rating,
          .penalty = m_cfg_.penalty,
      });
    }
  }
  if (m_cfg_.auto_list == ContingencyAuto::generators
      || m_cfg_.auto_list == ContingencyAuto::all)
  {
    if (m_cfg_.mode == ContingencyMode::preventive) {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = "contingency_auto = generators/all requires "
                     "contingency_mode = 'corrective' (or 'report')",
      });
    }
    for (std::size_t gi = 0; gi < gens.size(); ++gi) {
      const double pmax =
          gens[gi]
              .param_pmax(first_stage.uid(), first_stage.blocks().front().uid())
              .value_or(0.0);
      if (single_gen.contains(gi) || !(pmax > 0.0)) {
        continue;
      }
      m_ctg_.push_back(CtgItem {
          .uid = ++max_uid,
          .name = std::format("N-1 {}", gens[gi].generator().name),
          .gens = {gi},
          .rating = m_cfg_.rating,
          .penalty = m_cfg_.penalty,
      });
    }
  }
  return {};
}

bool Screener::ctg_active(const CtgItem& c, const StageLP& stage)
{
  if (c.active == nullptr) {
    return true;
  }
  if (const auto* v = std::get_if<IntBool>(c.active)) {
    return *v != 0;
  }
  if (const auto* v = std::get_if<std::vector<IntBool>>(c.active)) {
    const auto i = static_cast<std::size_t>(stage.stage_index());
    return i < v->size() ? (*v)[i] != 0 : true;
  }
  return true;
}

CheckLimit Screener::limit_of(std::size_t li,
                              ContingencyRating rating,
                              const ScenarioLP& scenario,
                              const StageLP& stage,
                              BlockUid buid) const
{
  const auto& line = *m_lines_[li];
  const auto su = stage.uid();
  const auto normal = line.normal_limit(scenario, stage, buid);
  const auto finite_or = [](double v)
  { return v < LinearProblem::DblMax ? v : kContingencyInf; };
  const auto pick = [&](bool fwd, double& value, RatingSource& src)
  {
    const auto ste = fwd ? line.param_ste_rating_ab(su, buid)
                         : line.param_ste_rating_ba(su, buid);
    const auto lte = fwd ? line.param_lte_rating_ab(su, buid)
                         : line.param_lte_rating_ba(su, buid);
    if (rating == ContingencyRating::ste && ste) {
      value = *ste;
      src = RatingSource::ste;
      return;
    }
    if (rating != ContingencyRating::normal && lte) {
      value = *lte;
      src = RatingSource::lte;
      return;
    }
    if (normal) {
      const double n = finite_or(fwd ? normal->first : normal->second);
      if (std::isfinite(n)) {
        value = n;
        src = RatingSource::normal;
      }
    }
  };
  CheckLimit lim;
  pick(true, lim.ab, lim.src_ab);
  pick(false, lim.ba, lim.src_ba);
  return lim;
}

std::expected<Topology*, Error> Screener::topology(const ScenarioLP& scenario,
                                                   const StageLP& stage,
                                                   BlockUid buid)
{
  const auto& opts = m_system_.options();
  // in-service status per line: 1 AC branch, 2 tie, 0 none
  std::vector<std::uint8_t> status(m_lines_.size(), 0);
  for (std::size_t li = 0; li < m_lines_.size(); ++li) {
    const auto& l = *m_lines_[li];
    if (m_bus_a_[li] < 0 || m_bus_b_[li] < 0 || l.is_loop()
        || !l.is_active(stage) || !l.is_in_service(scenario, stage, buid)
        || ctg_flow_terms(l, scenario, stage, buid).empty())
    {
      continue;
    }
    const auto kind = l.kvl_kind(stage.uid(), opts);
    if (kind == LineKvlKind::ac) {
      status[li] = 1;
    } else if (kind == LineKvlKind::tie) {
      status[li] = 2;
    }
  }
  auto key = std::pair {Uid {stage.uid()}, std::move(status)};
  if (const auto it = m_topo_.find(key); it != m_topo_.end()) {
    return &it->second;
  }
  const auto& st = key.second;
  // zero-impedance ties merge their buses (a tie has no LODF)
  std::vector<int> parent(static_cast<std::size_t>(m_num_buses_));
  std::ranges::iota(parent, 0);
  const auto root = [&](int x)
  {
    while (parent[static_cast<std::size_t>(x)] != x) {
      x = parent[static_cast<std::size_t>(x)];
    }
    return x;
  };
  for (std::size_t li = 0; li < st.size(); ++li) {
    if (st[li] == 2) {
      const int ra = root(m_bus_a_[li]);
      const int rb = root(m_bus_b_[li]);
      if (ra != rb) {
        parent[static_cast<std::size_t>(std::max(ra, rb))] = std::min(ra, rb);
      }
    }
  }
  Topology topo;
  topo.bus_root.reserve(parent.size());
  for (int n = 0; n < m_num_buses_; ++n) {
    topo.bus_root.push_back(root(n));
  }
  topo.branch_of_line.assign(m_lines_.size(), -1);
  std::vector<ptdf::Branch> branches;
  for (std::size_t li = 0; li < st.size(); ++li) {
    if (st[li] != 1) {
      continue;
    }
    const auto& l = *m_lines_[li];
    const int a = root(m_bus_a_[li]);
    const int b = root(m_bus_b_[li]);
    if (a == b) {
      continue;  // parallel to a tie: carries no DC flow of its own
    }
    // V² of the impedance base: kV², or line_pu_base_mva (#968)
    const double v2 =
        l.impedance_v2(stage.uid(), m_system_.options().line_pu_base_mva());
    const double tau = l.param_tap_ratio(stage.uid()).value_or(1.0);
    const double x = tau * l.param_reactance(stage.uid()).value_or(0.0) / v2;
    if (x < 0.0) {
      // Series compensation (#1129): B = A·diag(1/x)·Aᵀ is then indefinite
      // and the screening's factorisation assumes b > 0.  `preventive`
      // cannot secure the dispatch without the screening: an error.
      // `report` leaves this topology's blocks unscreened (warned and
      // counted in `unscreened_blocks`) and keeps the solve.
      if (m_cfg_.mode != ContingencyMode::report) {
        return std::unexpected(Error {
            .code = ErrorCode::InvalidInput,
            .message = std::format(
                "contingency check: line '{}' has a negative series "
                "reactance (series compensation), not supported by the "
                "LODF screening; contingency_mode = 'report' skips the "
                "blocks it is in service in",
                l.line().name),
        });
      }
      Topology unscreened;
      unscreened.branch_of_line.assign(m_lines_.size(), -1);
      unscreened.compensated_line = l.line().name;
      return &m_topo_.emplace(std::move(key), std::move(unscreened))
                  .first->second;
    }
    if (!(x > 0.0)) {
      continue;
    }
    topo.branch_of_line[li] = static_cast<int>(branches.size());
    branches.push_back({.from = a, .to = b, .b = 1.0 / x});
  }
  std::vector<int> refs;
  refs.reserve(m_pref_refs_.size());
  for (const int r : m_pref_refs_) {
    refs.push_back(root(r));
  }
  auto net = ptdf::PtdfNetwork::build(m_num_buses_, std::move(branches), refs);
  if (!net) {
    return std::unexpected(Error {
        .code = ErrorCode::SolverError,
        .message = std::format("contingency check: {}", net.error()),
    });
  }
  topo.net = std::make_unique<ptdf::PtdfNetwork>(std::move(*net));
  return &m_topo_.emplace(std::move(key), std::move(topo)).first->second;
}

std::expected<std::vector<Violation>, Error> Screener::check(bool full_pairs)
{
  std::vector<Violation> out;
  const auto& li = m_system_.linear_interface();
  const auto sol = li.get_col_sol();
  const auto value = [&](const std::vector<std::pair<ColIndex, double>>& t)
  {
    double v = 0.0;
    for (const auto& [c, k] : t) {
      v += k * sol[c];
    }
    return v;
  };
  const auto tol = m_cfg_.tolerance;
  for (const auto& scenario : m_system_.scene().scenarios()) {
    for (const auto& stage : m_system_.phase().stages()) {
      for (const auto& block : stage.blocks()) {
        const auto buid = block.uid();
        auto topo = topology(scenario, stage, buid);
        if (!topo) {
          return std::unexpected(std::move(topo.error()));
        }
        if ((*topo)->net == nullptr) {  // series-compensated (#1129)
          m_unscreened_.emplace(
              Uid {scenario.uid()}, Uid {stage.uid()}, Uid {buid});
          if (m_warned_.insert((*topo)->compensated_line).second) {
            SPDLOG_WARN(
                "contingency check (report): line '{}' has a negative "
                "series reactance (series compensation), not supported by "
                "the LODF screening: the blocks it is in service in are not "
                "screened",
                (*topo)->compensated_line);
          }
          continue;
        }
        auto& net = *(*topo)->net;
        const auto& bol = (*topo)->branch_of_line;
        // pre-contingency flows of the branches
        std::vector<double> f(m_lines_.size(), 0.0);
        for (std::size_t l = 0; l < m_lines_.size(); ++l) {
          if (bol[l] >= 0) {
            f[l] = value(ctg_flow_terms(*m_lines_[l], scenario, stage, buid));
          }
        }
        for (std::size_t c = 0; c < m_ctg_.size(); ++c) {
          const auto& ctg = m_ctg_[c];
          if (!ctg_active(ctg, stage)) {
            continue;
          }
          std::vector<int> out_br;
          std::vector<std::size_t> out_line;
          for (const auto l : ctg.lines) {
            if (bol[l] >= 0) {
              out_br.push_back(bol[l]);
              out_line.push_back(l);
            }
          }
          std::vector<double> df_gen(m_lines_.size(), 0.0);
          if (!ctg.gens.empty()) {
            std::vector<double> inj(static_cast<std::size_t>(m_num_buses_),
                                    0.0);
            bool any_gen = false;
            for (const auto gi : ctg.gens) {
              const auto& gcols =
                  m_system_.elements<GeneratorLP>()[gi].lookup_generation_cols(
                      scenario, stage);
              if (const auto it = gcols.find(buid); it != gcols.end()) {
                // at the tie root, the only node of the merged buses in
                // the network; (1 - lossfactor) as in the bus balance
                const auto& gen = m_system_.elements<GeneratorLP>()[gi];
                const double injected =
                    1.0 - gen.param_lossfactor(stage.uid(), buid).value_or(0.0);
                inj[static_cast<std::size_t>(
                    (*topo)->bus_root[static_cast<std::size_t>(
                        m_gen_bus_[gi])])] -= injected * sol[it->second];
                any_gen = true;
              }
            }
            if (!any_gen && out_br.empty()) {
              continue;
            }
            if (any_gen) {
              auto th = net.angles(inj);
              if (!th) {
                return std::unexpected(Error {
                    .code = ErrorCode::SolverError,
                    .message = std::format("contingency check: {}", th.error()),
                });
              }
              for (std::size_t m = 0; m < m_lines_.size(); ++m) {
                if (bol[m] >= 0) {
                  const auto& br =
                      net.branches()[static_cast<std::size_t>(bol[m])];
                  df_gen[m] = br.b
                      * ((*th)[static_cast<std::size_t>(br.from)]
                         - (*th)[static_cast<std::size_t>(br.to)]);
                }
              }
            }
          } else if (out_br.empty()) {
            continue;  // already out in this block
          }
          std::shared_ptr<const ptdf::Glodf> g;
          if (!out_br.empty()) {
            auto gr = net.glodf(out_br);
            if (!gr) {
              return std::unexpected(Error {
                  .code = ErrorCode::SolverError,
                  .message = std::format("contingency check: {}", gr.error()),
              });
            }
            g = std::move(*gr);
          }
          if (g && g->islanding) {
            if (m_cfg_.islanding == ContingencyIslanding::error) {
              return std::unexpected(Error {
                  .code = ErrorCode::InvalidInput,
                  .message = std::format(
                      "Contingency '{}' splits an island (stage {}, block "
                      "{}); contingency_islanding = error",
                      ctg.name,
                      stage.uid(),
                      buid),
              });
            }
            if (m_islanding_.emplace(Uid {stage.uid()}, c).second) {
              SPDLOG_WARN(
                  "Contingency '{}' splits an island in stage {} (block {} "
                  "and alike): skipped (contingency_islanding = skip)",
                  ctg.name,
                  stage.uid(),
                  buid);
            }
            continue;
          }
          // the order of `glodf->outaged` (sorted branch indices)
          const std::vector<int> empty_og;
          const auto& og = g ? g->outaged : empty_og;
          std::vector<std::size_t> og_line(og.size());
          for (std::size_t j = 0; j < og.size(); ++j) {
            for (std::size_t q = 0; q < out_br.size(); ++q) {
              if (out_br[q] == og[j]) {
                og_line[j] = out_line[q];
              }
            }
          }
          for (std::size_t m = 0; m < m_lines_.size(); ++m) {
            const int bm = bol[m];
            if (bm < 0
                || (ctg.monitored
                        ? !std::ranges::binary_search(*ctg.monitored, m)
                        : !m_monitored_flag_[m])
                || std::ranges::find(ctg.lines, m) != ctg.lines.end())
            {
              continue;
            }
            double gmax = ctg.gens.empty() ? 0.0 : 1.0;
            double post = f[m] + df_gen[m];
            for (std::size_t j = 0; j < og.size(); ++j) {
              const double gm = g->at(bm, j);
              gmax = std::max(gmax, std::abs(gm));
              post += gm * f[og_line[j]];
            }
            if (gmax < m_cfg_.lodf_threshold) {
              continue;
            }
            const auto lim = limit_of(m, ctg.rating, scenario, stage, buid);
            if (!lim.finite()) {
              continue;
            }
            const double excess = std::max(post - lim.ab, -lim.ba - post);
            if (full_pairs || excess > tol) {
              out.push_back(Violation {
                  .scenario = &scenario,
                  .stage = &stage,
                  .block = &block,
                  .ctg = c,
                  .line = m,
                  .pre = f[m],
                  .post = post,
                  .excess = excess,
                  .limit = lim,
                  .glodf = g,
                  .branch = bm,
                  .og_line = og_line,
              });
            }
          }
        }
      }
    }
  }
  return out;
}

int Screener::add_rows(std::vector<Violation>& viol, int round, bool take_all)
{
  auto& li = m_system_.linear_interface();
  // per block: worst first, one row per monitored line, capped
  std::ranges::stable_sort(viol,
                           [](const Violation& a, const Violation& b)
                           { return a.excess > b.excess; });
  std::map<std::tuple<Uid, Uid, Uid>, int> per_block;
  std::set<std::tuple<Uid, Uid, Uid, std::size_t>> line_taken;
  int added = 0;
  for (const auto& v : viol) {
    const auto su = Uid {v.scenario->uid()};
    const auto tu = Uid {v.stage->uid()};
    const auto bu = Uid {v.block->uid()};
    const PairKey key {su, tu, bu, v.ctg, v.line};
    if (m_rows_.contains(key)) {
      continue;  // a soft row that is violated, or solver tolerance
    }
    if (!take_all) {
      auto& n = per_block[{su, tu, bu}];
      if (n >= m_cfg_.max_rows_per_round
          || !line_taken.emplace(su, tu, bu, v.line).second)
      {
        continue;
      }
      ++n;
    }
    const auto& ctg = m_ctg_[v.ctg];
    const auto buid = v.block->uid();
    // f_m + Σ_j Γ_{m,j} f_{k_j}
    std::map<ColIndex, double> coef;
    for (const auto& [c, k] :
         ctg_flow_terms(*m_lines_[v.line], *v.scenario, *v.stage, buid))
    {
      coef[c] += k;
    }
    for (std::size_t j = 0; j < v.og_line.size(); ++j) {
      const double gm = v.glodf->at(v.branch, j);
      for (const auto& [c, k] :
           ctg_flow_terms(*m_lines_[v.og_line[j]], *v.scenario, *v.stage, buid))
      {
        coef[c] += gm * k;
      }
    }
    const auto ctx =
        make_block_context(v.scenario->uid(),
                           v.stage->uid(),
                           buid,
                           static_cast<int>(m_lines_[v.line]->uid()));
    SparseRow row {
        .lowb = std::isfinite(v.limit.ba) ? -v.limit.ba : -SparseRow::DblMax,
        .uppb = std::isfinite(v.limit.ab) ? v.limit.ab : SparseRow::DblMax,
        .class_name = Contingency::class_name.full_name(),
        .constraint_name = "flow",
        .variable_uid = ctg.uid,
        .context = ctx,
    };
    AddedRow rec {
        .scenario = v.scenario,
        .stage = v.stage,
        .block = v.block,
        .ctg = v.ctg,
        .line = v.line,
        .limit = v.limit,
        .round = round,
    };
    for (const auto& [c, k] : coef) {
      if (k != 0.0) {
        row[c] = k;
        rec.terms.emplace_back(c, k);
      }
    }
    if (ctg.penalty > 0.0) {
      const double cost =
          CostHelper::block_ecost(*v.scenario, *v.stage, *v.block, ctg.penalty);
      if (std::isfinite(v.limit.ab)) {
        rec.slack_up = li.add_col(SparseCol {
            .cost = cost,
            .class_name = Contingency::class_name.full_name(),
            .variable_name = "slackp",
            .variable_uid = ctg.uid,
            .context = ctx,
        });
        row[*rec.slack_up] = -1.0;
      }
      if (std::isfinite(v.limit.ba)) {
        rec.slack_dn = li.add_col(SparseCol {
            .cost = cost,
            .class_name = Contingency::class_name.full_name(),
            .variable_name = "slackn",
            .variable_uid = ctg.uid,
            .context = ctx,
        });
        row[*rec.slack_dn] = 1.0;
      }
    }
    std::ignore = li.add_row(row);
    // Replay record: the slack columns are auto-recorded (`add_col` after
    // the snapshot); without the row a reconstruct would carry them alone.
    // With boundary cuts in the LP the record moves the row ahead of the
    // cut block, so keep the index it returns.
    rec.row = li.record_dynamic_row(row);
    for (const auto src : {v.limit.src_ab, v.limit.src_ba}) {
      ++m_rating_counts_[std::string {source_name(src)}];
    }
    m_rows_.emplace(key, std::move(rec));
    ++added;
  }
  return added;
}

std::string Screener::ctg_lines(std::size_t c) const
{
  std::string s;
  for (const auto l : m_ctg_[c].lines) {
    if (!s.empty()) {
      s += ';';
    }
    s += m_lines_[l]->line().name;
  }
  return s;
}

void Screener::write_report(const std::vector<RoundLog>& rounds,
                            const std::vector<Violation>& residual,
                            const ContingencyStats& stats) const
{
  const auto dir =
      std::filesystem::path(m_system_.options().output_directory());
  std::error_code ec;
  sandbox_create_directories(dir, ec);
  const auto tag =
      std::format("s{}_p{}", m_system_.scene().uid(), m_system_.phase().uid());
  const auto num = [](const auto& v) { return std::format("{}", v); };
  const auto f6 = [](double v)
  { return std::isfinite(v) ? std::format("{:.6f}", v) : std::string {}; };

  CsvTable rtab {{
      {.name = "round", .kind = CsvKind::number},
      {.name = "violations", .kind = CsvKind::number},
      {.name = "rows_added", .kind = CsvKind::number},
      {.name = "max_violation_mw", .kind = CsvKind::number},
      {.name = "obj_value", .kind = CsvKind::number},
      {.name = "seconds", .kind = CsvKind::number},
  }};
  for (const auto& r : rounds) {
    rtab.add_row({
        num(r.round),
        num(r.violations),
        num(r.rows_added),
        f6(r.max_violation),
        std::format("{:.10g}", r.obj),
        std::format("{:.4f}", r.seconds),
    });
  }
  CsvTable stab {{
      {.name = "mode", .kind = CsvKind::text},
      {.name = "contingencies", .kind = CsvKind::number},
      {.name = "monitored", .kind = CsvKind::number},
      {.name = "topologies", .kind = CsvKind::number},
      {.name = "rows_added", .kind = CsvKind::number},
      {.name = "islanding_skipped", .kind = CsvKind::number},
      {.name = "initial_violations", .kind = CsvKind::number},
      {.name = "residual_violations", .kind = CsvKind::number},
      {.name = "max_initial_mw", .kind = CsvKind::number},
      {.name = "max_residual_mw", .kind = CsvKind::number},
      {.name = "rounds", .kind = CsvKind::number},
      {.name = "converged", .kind = CsvKind::number},
      {.name = "rating_ste", .kind = CsvKind::number},
      {.name = "rating_lte", .kind = CsvKind::number},
      {.name = "rating_normal", .kind = CsvKind::number},
      {.name = "unscreened_blocks", .kind = CsvKind::number},
  }};
  const auto count = [&](std::string_view s)
  {
    const auto it = m_rating_counts_.find(std::string {s});
    return it == m_rating_counts_.end() ? 0 : it->second;
  };
  stab.add_row({
      m_cfg_.mode == ContingencyMode::report ? "report" : "preventive",
      num(stats.contingencies),
      num(stats.monitored),
      num(stats.topologies),
      num(stats.rows_added),
      num(stats.islanding_skipped),
      num(stats.initial_violations),
      num(stats.residual_violations),
      f6(stats.max_initial),
      f6(stats.max_residual),
      num(stats.rounds),
      stats.converged ? "1" : "0",
      num(count("ste")),
      num(count("lte")),
      num(count("normal")),
      num(stats.unscreened_blocks),
  });
  for (const auto& [name, table] :
       {std::pair {"rounds", &rtab}, std::pair {"summary", &stab}})
  {
    if (auto w =
            table->write(dir / std::format("contingency_{}_{}.csv", name, tag));
        !w)
    {
      SPDLOG_WARN("contingency check: {}", w.error());
    }
  }

  // post-contingency flows of every added row and every residual
  // violation.  The leading columns match the N-1 reference files
  // (`contingency, line, flow, limit, rating_used, loading, dual,
  // violation, binding`): `limit` / `rating_used` are those of the flow
  // direction, `loading` = |flow| / limit, `dual` the row dual [$/MWh],
  // `violation` the MW above the limit (the soft-row slack, or the
  // residual overload), `binding` 1 when the row is at its limit.
  CsvTable ftab {{
      {.name = "contingency", .kind = CsvKind::text},
      {.name = "line", .kind = CsvKind::text},
      {.name = "flow", .kind = CsvKind::number},
      {.name = "limit", .kind = CsvKind::number},
      {.name = "rating_used", .kind = CsvKind::text},
      {.name = "loading", .kind = CsvKind::number},
      {.name = "dual", .kind = CsvKind::number},
      {.name = "violation", .kind = CsvKind::number},
      {.name = "binding", .kind = CsvKind::number},
      {.name = "kind", .kind = CsvKind::text},
      {.name = "scenario", .kind = CsvKind::number},
      {.name = "stage", .kind = CsvKind::number},
      {.name = "block", .kind = CsvKind::number},
      {.name = "outaged", .kind = CsvKind::text},
      {.name = "flow_pre", .kind = CsvKind::number},
      {.name = "limit_ab", .kind = CsvKind::number},
      {.name = "limit_ba", .kind = CsvKind::number},
      {.name = "rating_ab", .kind = CsvKind::text},
      {.name = "rating_ba", .kind = CsvKind::text},
      {.name = "round", .kind = CsvKind::number},
  }};
  struct Side
  {
    double limit {kContingencyInf};
    RatingSource src {RatingSource::none};
  };
  const auto side = [](double post, const CheckLimit& lim)
  {
    return post >= 0.0 ? Side {.limit = lim.ab, .src = lim.src_ab}
                       : Side {.limit = lim.ba, .src = lim.src_ba};
  };
  const auto loading = [](double post, double cap)
  {
    return std::isfinite(cap) && cap > 0.0 ? std::abs(post) / cap
                                           : kContingencyInf;
  };
  auto& li = m_system_.linear_interface();
  const auto sol = li.get_col_sol();
  const auto duals = li.get_row_dual();
  const double bind_tol = std::max(m_cfg_.tolerance, 1e-6);
  for (const auto& [key, r] : m_rows_) {
    const auto& line = *m_lines_[r.line];
    double post = 0.0;
    double slack = 0.0;
    for (const auto& [c, k] : r.terms) {
      post += k * sol[c];
    }
    if (r.slack_up) {
      slack += sol[*r.slack_up];
    }
    if (r.slack_dn) {
      slack += sol[*r.slack_dn];
    }
    double pre = 0.0;
    for (const auto& [c, k] :
         ctg_flow_terms(line, *r.scenario, *r.stage, r.block->uid()))
    {
      pre += k * sol[c];
    }
    const double cf = CostHelper::cost_factor(*r.scenario, *r.stage, *r.block);
    const double dual =
        duals.size() > static_cast<std::size_t>(r.row) && cf != 0.0
        ? duals[r.row] / cf
        : 0.0;
    const auto sd = side(post, r.limit);
    const bool binding =
        std::isfinite(sd.limit) && std::abs(post) >= sd.limit - bind_tol;
    ftab.add_row({
        m_ctg_[r.ctg].name,
        line.line().name,
        f6(post),
        f6(sd.limit),
        std::string {source_name(sd.src)},
        f6(loading(post, sd.limit)),
        std::format("{:.6g}", dual),
        f6(slack),
        binding ? "1" : "0",
        "row",
        num(r.scenario->uid()),
        num(r.stage->uid()),
        num(r.block->uid()),
        ctg_lines(r.ctg),
        f6(pre),
        f6(r.limit.ab),
        f6(r.limit.ba),
        std::string {source_name(r.limit.src_ab)},
        std::string {source_name(r.limit.src_ba)},
        num(r.round),
    });
  }
  for (const auto& v : residual) {
    const auto sd = side(v.post, v.limit);
    ftab.add_row({
        m_ctg_[v.ctg].name,
        m_lines_[v.line]->line().name,
        f6(v.post),
        f6(sd.limit),
        std::string {source_name(sd.src)},
        f6(loading(v.post, sd.limit)),
        "",
        f6(v.excess),
        "0",
        "violation",
        num(v.scenario->uid()),
        num(v.stage->uid()),
        num(v.block->uid()),
        ctg_lines(v.ctg),
        f6(v.pre),
        f6(v.limit.ab),
        f6(v.limit.ba),
        std::string {source_name(v.limit.src_ab)},
        std::string {source_name(v.limit.src_ba)},
        "",
    });
  }
  if (auto w = ftab.write(dir / std::format("contingency_flows_{}.csv", tag));
      !w)
  {
    SPDLOG_WARN("contingency check: {}", w.error());
  }
}

[[nodiscard]] double max_excess(const std::vector<Violation>& v)
{
  double m = 0.0;
  for (const auto& x : v) {
    m = std::max(m, x.excess);
  }
  return m;
}

/// The re-solves of the `preventive` loop.
///
/// LP: one dual simplex per batch of rows (the new rows enter basic).
///
/// MIP: the post-MIP polish leaves the frozen-plan LP (integers pinned at
/// the incumbent, `SolverBackend::unfix_mip`), so a re-solve alone would
/// keep the commitment of the UNSECURED dispatch.  That cheap LP only
/// collects rows: the C81 rows hold for every commitment, so none is
/// wrong at another one.  Once it is secure, or infeasible, the plan is
/// released and the full MIP re-solved with the rows; `mip_pending` says
/// that rows were added since the last MIP solve, and the caller never
/// stops while it is set.
class PreventiveSolver
{
public:
  PreventiveSolver(SystemLP& system, const SolverOptions& options)
      : m_system_(system)
      , m_options_(options)
      , m_warm_(options)
      , m_is_mip_(!system.linear_interface().declared_integer_cols().empty()
                  || system.linear_interface().has_integer_cols()
                  || system.linear_interface().sos2_set_count() > 0)
  {
    // a polish without crossover leaves no basis to start a dual simplex
    if (!m_is_mip_ || options.mip_polish_crossover != CrossoverMode::none) {
      m_warm_.algorithm = LPAlgo::dual;
    }
    keep_start();
  }

  /// Re-solve after `rows_added` (false: the MIP owed by earlier rounds).
  [[nodiscard]] std::expected<void, Error> solve(bool rows_added)
  {
    if (!m_is_mip_) {
      return checked(m_system_.resolve(m_warm_));
    }
    auto& li = m_system_.linear_interface();
    m_mip_pending_ = m_mip_pending_ || rows_added;
    if (rows_added && li.mip_fixed()) {
      if (const auto lp = checked(m_system_.resolve(m_warm_)); lp) {
        keep_start();
        return {};
      }
      SPDLOG_INFO(
          "contingency: the commitment of the last MIP cannot meet the "
          "post-contingency rows; re-solving the MIP");
    }
    return solve_mip();
  }

  [[nodiscard]] bool is_mip() const noexcept { return m_is_mip_; }
  /// Rows were added since the last MIP solve.
  [[nodiscard]] bool mip_pending() const noexcept { return m_mip_pending_; }
  [[nodiscard]] int mip_resolves() const noexcept { return m_mip_resolves_; }
  /// Why the last MIP re-solve is not proven optimal (a limit stop with an
  /// incumbent); empty otherwise.
  [[nodiscard]] const std::string& incumbent_stop() const noexcept
  {
    return m_incumbent_stop_;
  }

private:
  [[nodiscard]] static std::expected<void, Error> checked(
      std::expected<int, Error> result)
  {
    if (!result) {
      return std::unexpected(std::move(result.error()));
    }
    if (*result != 0) {
      return std::unexpected(Error {
          .code = ErrorCode::SolverError,
          .message = std::format("LP not optimal (status {})", *result),
      });
    }
    return {};
  }

  /// Copy the current solution: the MIP start of the next MIP re-solve.
  void keep_start()
  {
    if (m_is_mip_) {
      const auto x = m_system_.linear_interface().get_col_sol_raw();
      m_start_.assign(x.begin(), x.end());
    }
  }

  [[nodiscard]] std::expected<void, Error> solve_mip()
  {
    auto& li = m_system_.linear_interface();
    if (li.mip_fixed()) {
      std::ignore = li.unfix_mip();
    }
    // slack columns added since the copy start at 0 (`repair` fixes it)
    m_start_.resize(static_cast<std::size_t>(li.get_numcols()), 0.0);
    std::ignore = li.set_mip_start(m_start_, MipStartEffort::repair);
    auto result = checked(m_system_.resolve(m_options_));
    ++m_mip_resolves_;
    m_incumbent_stop_.clear();
    if (!result) {
      // stopped at a limit with an incumbent: a secured dispatch, not
      // proven optimal (the caller reports it so, as for the first MIP)
      if (result.error().code != ErrorCode::SolverError
          || !li.has_usable_solution())
      {
        return result;
      }
      if (!li.is_optimal()) {
        li.mark_duals_unavailable();
      }
      m_incumbent_stop_ = std::move(result.error().message);
    }
    m_mip_pending_ = false;
    keep_start();
    return {};
  }

  // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members)
  // a short-lived helper of `contingency_refine`, never outlives either
  SystemLP& m_system_;
  const SolverOptions& m_options_;
  // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)
  SolverOptions m_warm_;
  bool m_is_mip_ {false};
  bool m_mip_pending_ {false};
  int m_mip_resolves_ {0};
  std::string m_incumbent_stop_ {};
  std::vector<double> m_start_ {};
};

}  // namespace

std::expected<ContingencyStats, Error> contingency_refine(
    SystemLP& system, const SolverOptions& solver_options)
{
  const auto& opts = system.options();
  auto cfg = ContingencyConfig::from(opts.model_options());
  if (!cfg) {
    return std::unexpected(Error {
        .code = ErrorCode::InvalidInput,
        .message = std::move(cfg.error()),
    });
  }
  ContingencyStats stats;
  if (cfg->mode == ContingencyMode::off) {
    return stats;
  }
  if (opts.use_single_bus()) {
    SPDLOG_WARN("contingency check: single-bus model, no network (skipped)");
    return stats;
  }
  if (cfg->mode == ContingencyMode::corrective) {
    return contingency_corrective_refine(system, solver_options, *cfg);
  }
  if (opts.use_lindistflow()) {
    SPDLOG_WARN(
        "contingency check: the LODF screening is for the DC network "
        "model (skipped under network_model = lindistflow)");
    return stats;
  }
  if (!opts.use_kirchhoff()) {
    SPDLOG_WARN(
        "contingency check: use_kirchhoff = false (transport model): the "
        "pre-contingency flows do not follow KVL, the LODF estimate is "
        "approximate");
  }
  const auto& li = system.linear_interface();
  system.rebuild_collections_if_needed();
  Screener sc(system, *cfg);
  if (auto p = sc.prepare(); !p) {
    return std::unexpected(std::move(p.error()));
  }
  stats.contingencies = sc.num_contingencies();
  stats.monitored = sc.num_monitored();
  if (stats.contingencies == 0) {
    SPDLOG_INFO(
        "contingency check: no contingency (empty contingency_array and "
        "contingency_auto = none)");
    return stats;
  }

  std::vector<RoundLog> rounds;
  const auto t0 = std::chrono::steady_clock::now();
  auto tick = t0;
  const auto lap = [&]
  {
    const auto now = std::chrono::steady_clock::now();
    const double s = std::chrono::duration<double>(now - tick).count();
    tick = now;
    return s;
  };

  const bool full = cfg->screening == ContingencyScreening::full
      && cfg->mode == ContingencyMode::preventive;
  auto viol = sc.check(full);
  if (!viol) {
    return std::unexpected(std::move(viol.error()));
  }
  const auto count_real = [&](const std::vector<Violation>& v)
  {
    return static_cast<int>(std::ranges::count_if(
        v, [&](const Violation& x) { return x.excess > cfg->tolerance; }));
  };
  stats.initial_violations = count_real(*viol);
  stats.max_initial = std::max(0.0, max_excess(*viol));

  if (cfg->mode == ContingencyMode::preventive) {
    PreventiveSolver solver(system, solver_options);
    while (true) {
      const int round = stats.rounds + 1;
      RoundLog log {
          .round = round,
          .violations = count_real(*viol),
          .max_violation = std::max(0.0, max_excess(*viol)),
      };
      const bool take_all = full && round == 1;
      if (round <= cfg->max_rounds && (log.violations > 0 || take_all)) {
        // 0: only soft / tolerance-level violations remain
        log.rows_added = sc.add_rows(*viol, round, take_all);
      }
      if (log.rows_added == 0 && !solver.mip_pending()) {
        break;
      }
      stats.rows_added += log.rows_added;
      if (auto solved = solver.solve(log.rows_added > 0); !solved) {
        auto err = std::move(solved.error());
        err.message = std::format(
            "contingency round {}: {}; hard post-contingency rows may be "
            "infeasible: give contingency_penalty",
            round,
            err.message);
        return std::unexpected(std::move(err));
      }
      stats.rounds = round;
      stats.mip_resolves = solver.mip_resolves();
      stats.incumbent_stop = solver.incumbent_stop();
      log.obj = li.get_obj_value();
      log.seconds = lap();
      rounds.push_back(log);
      std::string_view what;
      if (solver.is_mip()) {
        what = solver.mip_pending() ? " (commitment fixed)" : " (MIP)";
      }
      SPDLOG_INFO(
          "contingency round {}{}: {} violation(s) (max {:.3f} MW), {} "
          "row(s) added, obj {:.8g}",
          round,
          what,
          log.violations,
          log.max_violation,
          log.rows_added,
          log.obj);
      viol = sc.check(/*full_pairs=*/false);
      if (!viol) {
        return std::unexpected(std::move(viol.error()));
      }
    }
  }

  // the final (cheap, always-on) check
  if (full || cfg->mode == ContingencyMode::report) {
    if (auto v = sc.check(/*full_pairs=*/false); v) {
      viol = std::move(v);
    } else {
      return std::unexpected(std::move(v.error()));
    }
  }
  std::erase_if(*viol,
                [&](const Violation& x) { return x.excess <= cfg->tolerance; });
  stats.residual_violations = static_cast<int>(viol->size());
  stats.max_residual = std::max(0.0, max_excess(*viol));
  stats.unscreened_blocks = sc.unscreened_blocks();
  // an unscreened block proves nothing: not converged (#1129)
  stats.converged =
      stats.residual_violations == 0 && stats.unscreened_blocks == 0;
  stats.topologies = sc.num_topologies();
  stats.islanding_skipped = sc.islanding_skipped();
  if (cfg->mode == ContingencyMode::report) {
    rounds.push_back(RoundLog {
        .round = 0,
        .violations = stats.residual_violations,
        .max_violation = stats.max_residual,
        .obj = li.get_obj_value(),
        .seconds = lap(),
    });
  }

  const auto& rc = sc.rating_counts();
  const auto rcount = [&](std::string_view s)
  {
    const auto it = rc.find(std::string {s});
    return it == rc.end() ? 0 : it->second;
  };
  if (stats.unscreened_blocks > 0) {
    SPDLOG_WARN(
        "contingency check ({}): {} block(s) not screened (series-compensated "
        "branch in service); the outcome below covers the other blocks",
        cfg->mode == ContingencyMode::report ? "report" : "preventive",
        stats.unscreened_blocks);
  }
  if (stats.residual_violations == 0) {
    SPDLOG_INFO(
        "contingency check ({}): {} contingencies x {} monitored lines, {} "
        "topolog{}, {} row(s) in {} round(s), no violation above {} MW "
        "(row limits: ste {}, lte {}, normal {})",
        cfg->mode == ContingencyMode::report ? "report" : "preventive",
        stats.contingencies,
        stats.monitored,
        stats.topologies,
        stats.topologies == 1 ? "y" : "ies",
        stats.rows_added,
        stats.rounds,
        cfg->tolerance,
        rcount("ste"),
        rcount("lte"),
        rcount("normal"));
  } else {
    SPDLOG_WARN(
        "contingency check ({}): {} post-contingency violation(s) remain "
        "(max {:.3f} MW) after {} round(s) / {} row(s); see "
        "contingency_flows_s{}_p{}.csv",
        cfg->mode == ContingencyMode::report ? "report" : "preventive",
        stats.residual_violations,
        stats.max_residual,
        stats.rounds,
        stats.rows_added,
        system.scene().uid(),
        system.phase().uid());
  }
  sc.write_report(rounds, *viol, stats);
  return stats;
}

}  // namespace gtopt
