// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      contingency_corrective.cpp
 * @brief     Corrective N-1 redispatch (`contingency_mode = "corrective"`)
 * @date      Tue Dec 15 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements the corrective security-constrained LP of Arroyo & Galiana
 * (2005) and Ribeiro et al. (2025), eqs. (16)-(31):
 *
 * - pre-contingency dispatch `g0`, served load `d0` and scheduled up/down
 *   spinning reserves `r_up`, `r_dn` come from `GeneratorLP`, `DemandLP`
 *   and `ReserveProvisionLP` (including `ReserveProvision.demand`);
 * - for every contingency `k` (branch set and/or generator set out) and
 *   block `b`, post-outage redispatch deltas `dg_{g,k}`, `dd_{d,k}` are
 *   bounded by the scheduled reserves:
 *     `-r_dn_g <= dg_{g,k} <= r_up_g`,  `-r_up_d <= dd_{d,k} <= r_dn_d`
 *   (a resource without a reserve provision on one side cannot move on
 *   that side; the tripped units have `g_{h,k} = 0`);
 * - post-outage DC nodal balances with per-contingency angles `theta_{n,k}`
 *   (rows in physical units,
 *   `f_{l,k} = b_l (theta_{a,k} - theta_{b,k} - phi_l)`, with `theta`
 *   columns carrying `.scale = 1 / scale_theta` so `flatten()` emits
 *   `b_l / scale_theta` on `theta_LP`, matching `Bus.theta`), and
 *   post-outage line ratings; every other term of the base balance (line
 *   losses, batteries, compressor motors) stays at its base value;
 * - zero objective coefficient on `dg`, `dd` and `theta_k`: reserve costs
 *   are paid on the scheduled `r_up` / `r_dn` offers;
 * - after one warm-started re-solve, the dual `pi_{n,k}` of bus `n`'s KCL
 *   row in contingency `k` gives the nodal security price
 *   `ps_n = sum_k pi_{n,k}` and the nodal energy price
 *   `pe_n = pi_{n,0} + ps_n` (Tables 11 and 17-18 of Ribeiro et al.).
 *
 * With `contingency_corrective_minutes = tau > 0` (NTSyCS Art. 5-30),
 * immediate (`t = 0+`) post-outage flows `f_m + sum_j Gamma_{m,j} f_j`
 * plus the tripped units' PTDF shift must satisfy the STE rating before
 * the recourse acts, and the post-window deltas are additionally capped
 * by `Commitment.ramp_up` / `ramp_down` * tau/60 and brought back within
 * `contingency_post_rating` (default `lte`).
 *
 * Island detection uses union-find over surviving AC branches and
 * zero-impedance ties, so series-compensated branches (`x_tau < 0`) are
 * supported (unlike the LODF preventive screening).
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <format>
#include <limits>
#include <map>
#include <memory>
#include <numbers>
#include <numeric>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/bus_lp.hpp>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/contingency_check.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_scaling.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/ptdf_lodf.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/std_compat.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

namespace
{

constexpr double kInf = std::numeric_limits<double>::infinity();
/// Remainder of two per-unit balance coefficients that cancel.
constexpr double kCorrectiveZeroCoef = 1e-12;

[[nodiscard]] std::vector<std::pair<ColIndex, double>> base_flow_terms(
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

/// Disjoint-set union over bus indices.
class Dsu
{
public:
  explicit Dsu(int n)
      : parent_(static_cast<std::size_t>(n))
      , members_(static_cast<std::size_t>(n))
  {
    std::ranges::iota(parent_, 0);
    for (int i = 0; i < n; ++i) {
      members_[static_cast<std::size_t>(i)].push_back(i);
    }
  }

  [[nodiscard]] int find(int x) const noexcept
  {
    while (parent_[static_cast<std::size_t>(x)] != x) {
      x = parent_[static_cast<std::size_t>(x)];
    }
    return x;
  }

  void unite(int a, int b)
  {
    const int ra = find(a);
    const int rb = find(b);
    if (ra == rb) {
      return;
    }
    const int keep = std::min(ra, rb);
    const int drop = std::max(ra, rb);
    parent_[static_cast<std::size_t>(drop)] = keep;
    auto& dst = members_[static_cast<std::size_t>(keep)];
    auto& src = members_[static_cast<std::size_t>(drop)];
    dst.insert(dst.end(), src.begin(), src.end());
    src.clear();
  }

  [[nodiscard]] std::vector<std::vector<int>> components() const
  {
    std::vector<std::vector<int>> out;
    for (std::size_t i = 0; i < parent_.size(); ++i) {
      if (std::cmp_equal(parent_[i], i)) {
        out.push_back(members_[i]);
      }
    }
    return out;
  }

private:
  std::vector<int> parent_;
  std::vector<std::vector<int>> members_;
};

struct Ctg
{
  Uid uid {unknown_uid};
  std::string name {};
  std::vector<std::size_t> lines {};
  std::vector<std::size_t> gens {};
  ContingencyRating rating {ContingencyRating::ste};
  ContingencyRating post_rating {ContingencyRating::ste};
  double penalty {0.0};
  const Active* active {nullptr};
  std::optional<std::vector<std::size_t>> monitored {};
};

/// Value of an optional column in @p sol; 0 when it was not built.
[[nodiscard]] double corrective_value(ScaledView sol,
                                      std::optional<ColIndex> col) noexcept
{
  return col ? sol[*col] : 0.0;
}

struct CorrectiveLimit
{
  double ab {kInf};
  double ba {kInf};
};

struct GenBlockCols
{
  ColIndex g0 {};
  /// Offline (cold) up provisions (`ReserveProvision.offline`), a subset
  /// of `up`: delivered only by starting the unit.
  std::vector<ColIndex> up_off {};
  /// Bus-balance coefficient `1 − lossfactor` of the unit's output, the
  /// same one `GeneratorLP` stamps into the base balance row.
  double inj {1.0};
  std::vector<ColIndex> up {};
  std::vector<ColIndex> dn {};
};

struct DemBlockCols
{
  /// Pre-contingency served load `d0 = Σ cols + offset` (every tranche
  /// of a stepwise failure curve; `offset = lmax` under Option C).
  std::vector<ColIndex> d0 {};
  double offset {0.0};
  double lmax {0.0};  ///< post-capacity-clamp lmax of the block
  /// Bus-balance coefficient `1 + lossfactor` of the served load, the
  /// same one `DemandLP` stamps into the base balance row.
  double draw {1.0};
  std::vector<ColIndex> up {};
  std::vector<ColIndex> dn {};
};

struct FlowRecord
{
  const ScenarioLP* scenario {nullptr};
  const StageLP* stage {nullptr};
  const BlockLP* block {nullptr};
  std::size_t ctg {0};
  std::size_t line {0};
  bool immediate {false};
  CorrectiveLimit limit {};
  double b_lp {0.0};
  /// Phase shift of a post-window flow `b (θ_a − θ_b) + shift_mw`
  /// (fixed) `− b_alpha · α` (controllable angle column).
  double shift_mw {0.0};
  double b_alpha {0.0};
  std::optional<ColIndex> alpha {};
  std::optional<ColIndex> th_a {};
  std::optional<ColIndex> th_b {};
  std::vector<std::pair<ColIndex, double>> pre_terms {};
  std::vector<std::pair<ColIndex, double>> post_terms {};
  RowIndex row {};
  std::optional<ColIndex> slack_up {};
  std::optional<ColIndex> slack_dn {};
};

/// Phase-shift part of a branch flow: `shift_mw − b_alpha · α`.
struct PhaseShiftTerm
{
  double shift_mw {0.0};  ///< −b φ of a fixed shift
  double b_alpha {0.0};  ///< b π/180 of a controllable one, MW/deg
  std::optional<ColIndex> alpha {};  ///< its angle column [deg]
};

struct RedispatchRecord
{
  const ScenarioLP* scenario {nullptr};
  const StageLP* stage {nullptr};
  const BlockLP* block {nullptr};
  std::size_t ctg {0};
  bool is_gen {false};
  std::size_t elem {0};
  bool tripped {false};
  /// Pre-contingency output / served load `p0 = Σ p0_cols + p0_offset`.
  std::vector<ColIndex> p0_cols {};
  double p0_offset {0.0};
  std::optional<ColIndex> delta {};
  std::vector<ColIndex> up {};
  std::vector<ColIndex> dn {};
};

struct PriceRecord
{
  const ScenarioLP* scenario {nullptr};
  const StageLP* stage {nullptr};
  const BlockLP* block {nullptr};
  std::size_t bus {0};
  RowIndex pi0_row {};
  std::vector<RowIndex> pi_k_rows {};
};

class CorrectiveBuilder
{
public:
  CorrectiveBuilder(SystemLP& system, const ContingencyConfig& cfg)
      : m_system_(system)
      , m_cfg_(cfg)
  {
  }

  [[nodiscard]] std::expected<void, Error> prepare();
  [[nodiscard]] std::expected<ContingencyStats, Error> build_and_solve(
      const SolverOptions& solver_options);

private:
  [[nodiscard]] std::expected<void, Error> resolve_contingencies();
  [[nodiscard]] std::expected<void, Error> build_block(
      const ScenarioLP& scenario, const StageLP& stage, const BlockLP& block);
  [[nodiscard]] CorrectiveLimit limit_of(std::size_t li,
                                         ContingencyRating rating,
                                         const ScenarioLP& scenario,
                                         const StageLP& stage,
                                         BlockUid buid) const;
  [[nodiscard]] static bool ctg_active(const Ctg& c, const StageLP& stage);
  [[nodiscard]] bool is_monitored(std::size_t li, const Ctg& c) const noexcept;
  [[nodiscard]] double b_phys_of(std::size_t li, StageUid suid) const;
  /// Phase-shift part of the DC flow `f = b (θ_a − θ_b − φ)`.
  [[nodiscard]] PhaseShiftTerm phase_shift_of(std::size_t li,
                                              double b_lp,
                                              const ScenarioLP& scenario,
                                              const StageLP& stage,
                                              BlockUid buid) const;
  [[nodiscard]] static double post_flow(const FlowRecord& rec,
                                        ScaledView sol) noexcept;
  /// Queue a structural row and return its future RowIndex; flushes in
  /// batches so per-row `Highs::addRow` (O(nnz) per call) is not paid
  /// on large contingency sets.
  RowIndex queue_row(SparseRow row);
  void flush_rows();
  void write_reports(const ContingencyStats& stats) const;

  // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members)
  SystemLP& m_system_;
  const ContingencyConfig& m_cfg_;
  // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)

  std::vector<const BusLP*> m_buses_ {};
  std::vector<int> m_pref_refs_ {};
  std::vector<const LineLP*> m_lines_ {};
  std::vector<int> m_bus_a_ {};
  std::vector<int> m_bus_b_ {};
  std::vector<bool> m_monitored_ {};
  std::vector<const GeneratorLP*> m_gens_ {};
  std::vector<int> m_gen_bus_ {};
  std::vector<std::vector<const CommitmentLP*>> m_gen_cmts_ {};
  std::vector<const DemandLP*> m_dems_ {};
  std::vector<int> m_dem_bus_ {};
  std::vector<Ctg> m_ctg_ {};
  std::map<std::pair<Uid, std::size_t>, int> m_islanding_ {};
  std::set<std::size_t> m_shed_no_immediate_ {};

  std::vector<FlowRecord> m_flows_ {};
  std::vector<RedispatchRecord> m_redispatch_ {};
  std::vector<PriceRecord> m_prices_ {};
  std::map<std::tuple<Uid, Uid, Uid, std::size_t>, std::size_t> m_price_idx_ {};
  std::vector<SparseRow> m_pending_rows_ {};
  int m_cols_added_ {0};
  int m_rows_added_ {0};
};

RowIndex CorrectiveBuilder::queue_row(SparseRow row)
{
  const auto idx = RowIndex {m_system_.linear_interface().get_numrows()
                             + static_cast<Index>(m_pending_rows_.size())};
  m_pending_rows_.push_back(std::move(row));
  ++m_rows_added_;
  if (m_pending_rows_.size() >= 16384) {
    flush_rows();
  }
  return idx;
}

void CorrectiveBuilder::flush_rows()
{
  if (m_pending_rows_.empty()) {
    return;
  }
  auto& li = m_system_.linear_interface();
  if (li.base_numrows() == li.get_numrows()
      && li.low_memory_mode() == LowMemoryMode::off)
  {
    li.add_rows(m_pending_rows_);
    li.save_base_numrows();
  } else {
    for (const auto& row : m_pending_rows_) {
      std::ignore = li.add_row(row);
      std::ignore = li.record_dynamic_row(row);
    }
  }
  m_pending_rows_.clear();
}

bool CorrectiveBuilder::ctg_active(const Ctg& c, const StageLP& stage)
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

bool CorrectiveBuilder::is_monitored(std::size_t li,
                                     const Ctg& c) const noexcept
{
  return c.monitored ? std::ranges::binary_search(*c.monitored, li)
                     : m_monitored_[li];
}

double CorrectiveBuilder::b_phys_of(std::size_t li, StageUid suid) const
{
  const auto& opts = m_system_.options();
  const auto& line = *m_lines_[li];
  const double v2 = line.impedance_v2(suid, opts.line_pu_base_mva());
  const double tau = line.param_tap_ratio(suid).value_or(1.0);
  const double x = tau * line.param_reactance(suid).value_or(0.0) / v2;
  return (x != 0.0 && std::isfinite(x)) ? 1.0 / x : 0.0;
}

PhaseShiftTerm CorrectiveBuilder::phase_shift_of(std::size_t li,
                                                 double b_lp,
                                                 const ScenarioLP& scenario,
                                                 const StageLP& stage,
                                                 BlockUid buid) const
{
  constexpr double rad = std::numbers::pi / 180.0;
  const auto& line = *m_lines_[li];
  if (!line.is_controllable_pst()) {
    const double deg = line.param_phase_shift_deg(stage.uid()).value_or(0.0);
    return {.shift_mw = -b_lp * deg * rad};
  }
  const auto& cols = line.phase_shift_cols_at(scenario, stage);
  if (const auto it = cols.find(buid); it != cols.end()) {
    return {.b_alpha = b_lp * rad, .alpha = it->second};
  }
  return {};
}

std::expected<void, Error> CorrectiveBuilder::resolve_contingencies()
{
  const auto& opts = m_system_.options();
  const auto& first_stage = m_system_.phase().stages().front();
  Uid max_uid = 0;
  std::set<std::size_t> single_line;
  std::set<std::size_t> single_gen;

  const auto line_by_sid =
      [&](const SingleId& sid) -> std::optional<std::size_t>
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
  const auto gen_by_sid = [&](const SingleId& sid) -> std::optional<std::size_t>
  {
    for (std::size_t i = 0; i < m_gens_.size(); ++i) {
      const auto& g = m_gens_[i]->generator();
      if (std::holds_alternative<Uid>(sid) ? g.uid == std::get<Uid>(sid)
                                           : g.name == std::get<Name>(sid))
      {
        return i;
      }
    }
    return std::nullopt;
  };
  const auto sid_text = [](const SingleId& sid)
  {
    return std::holds_alternative<Uid>(sid)
        ? std::format("uid {}", std::get<Uid>(sid))
        : std::get<Name>(sid);
  };

  for (const auto& c : m_system_.system().contingency_array) {
    max_uid = std::max(max_uid, c.uid);
    if (c.active && std::holds_alternative<FileSched>(*c.active)) {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = std::format(
              "Contingency '{}': file-backed 'active' is not supported",
              c.name),
      });
    }
    Ctg item {
        .uid = c.uid,
        .name = c.name,
        .rating = m_cfg_.rating,
        .penalty = c.penalty.value_or(m_cfg_.penalty),
        .active = c.active ? &*c.active : nullptr,
    };
    item.post_rating = m_cfg_.post_rating;
    if (c.rating) {
      if (!parse_rating(*c.rating, item.rating)) {
        return std::unexpected(Error {
            .code = ErrorCode::InvalidInput,
            .message = std::format(
                "Contingency '{}': rating must be normal, lte or ste", c.name),
        });
      }
      item.post_rating = item.rating;
    }
    for (const auto& sid : c.lines) {
      const auto li = line_by_sid(sid);
      if (!li) {
        return std::unexpected(Error {
            .code = ErrorCode::InvalidInput,
            .message = std::format(
                "Contingency '{}': unknown line {}", c.name, sid_text(sid)),
        });
      }
      const auto& l = *m_lines_[*li];
      const auto kind =
          l.is_loop() ? LineKvlKind::dc : l.kvl_kind(first_stage.uid(), opts);
      if (kind != LineKvlKind::ac) {
        return std::unexpected(Error {
            .code = ErrorCode::InvalidInput,
            .message =
                std::format("Contingency '{}': line '{}' is not an AC branch",
                            c.name,
                            l.line().name),
        });
      }
      if (!std::ranges::contains(item.lines, *li)) {
        item.lines.push_back(*li);
      }
    }
    for (const auto& sid : c.generators) {
      const auto gi = gen_by_sid(sid);
      if (!gi || m_gen_bus_[*gi] < 0) {
        return std::unexpected(Error {
            .code = ErrorCode::InvalidInput,
            .message = std::format("Contingency '{}': unknown generator {}",
                                   c.name,
                                   sid_text(sid)),
        });
      }
      if (!std::ranges::contains(item.gens, *gi)) {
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
    if (item.lines.size() == 1) {
      single_line.insert(item.lines.front());
    }
    if (item.gens.size() == 1) {
      single_gen.insert(item.gens.front());
    }
    if (c.monitored.has_value()) {
      std::vector<std::size_t> mon;
      for (const auto& sid : c.monitored.value_or(Array<SingleId> {})) {
        const auto li = line_by_sid(sid);
        if (!li) {
          return std::unexpected(Error {
              .code = ErrorCode::InvalidInput,
              .message =
                  std::format("Contingency '{}': unknown monitored line {}",
                              c.name,
                              sid_text(sid)),
          });
        }
        mon.push_back(*li);
      }
      std::ranges::sort(mon);
      const auto [first, last] = std::ranges::unique(mon);
      mon.erase(first, last);
      item.monitored = std::move(mon);
    }
    m_ctg_.push_back(std::move(item));
  }

  if (m_cfg_.auto_list == ContingencyAuto::lines
      || m_cfg_.auto_list == ContingencyAuto::all)
  {
    for (std::size_t li = 0; li < m_lines_.size(); ++li) {
      const auto& l = *m_lines_[li];
      if (single_line.contains(li) || l.is_loop()
          || l.kvl_kind(first_stage.uid(), opts) != LineKvlKind::ac)
      {
        continue;
      }
      const double kv = l.param_voltage(first_stage.uid()).value_or(0.0);
      if (m_cfg_.min_kv > 0.0 && kv < m_cfg_.min_kv) {
        continue;
      }
      m_ctg_.push_back(Ctg {
          .uid = ++max_uid,
          .name = std::format("N-1 {}", l.line().name),
          .lines = {li},
          .rating = m_cfg_.rating,
          .post_rating = m_cfg_.post_rating,
          .penalty = m_cfg_.penalty,
      });
    }
  }
  if (m_cfg_.auto_list == ContingencyAuto::generators
      || m_cfg_.auto_list == ContingencyAuto::all)
  {
    const auto buid = first_stage.blocks().front().uid();
    for (std::size_t gi = 0; gi < m_gens_.size(); ++gi) {
      const double pmax =
          m_gens_[gi]->param_pmax(first_stage.uid(), buid).value_or(0.0);
      if (single_gen.contains(gi) || m_gen_bus_[gi] < 0 || !(pmax > 0.0)) {
        continue;
      }
      m_ctg_.push_back(Ctg {
          .uid = ++max_uid,
          .name = std::format("N-1 {}", m_gens_[gi]->generator().name),
          .gens = {gi},
          .rating = m_cfg_.rating,
          .post_rating = m_cfg_.post_rating,
          .penalty = m_cfg_.penalty,
      });
    }
  }
  return {};
}

std::expected<void, Error> CorrectiveBuilder::prepare()
{
  for (const auto& bus : m_system_.elements<BusLP>()) {
    m_buses_.push_back(&bus);
    if (bus.reference_theta()) {
      m_pref_refs_.push_back(static_cast<int>(m_buses_.size() - 1));
    }
  }
  const auto bus_index = [&](const BusLPSId& sid) -> int
  {
    try {
      return static_cast<int>(m_system_.element_index(sid));
    } catch (const std::out_of_range&) {
      return -1;
    }
  };
  for (const auto& line : m_system_.elements<LineLP>()) {
    m_lines_.push_back(&line);
    m_bus_a_.push_back(bus_index(line.bus_a_sid()));
    m_bus_b_.push_back(bus_index(line.bus_b_sid()));
    m_monitored_.push_back(line.line().monitored.value_or(true));
  }
  for (const auto& g : m_system_.elements<GeneratorLP>()) {
    m_gens_.push_back(&g);
    m_gen_bus_.push_back(bus_index(g.bus_sid()));
  }
  m_gen_cmts_.resize(m_gens_.size());
  for (const auto& cm : m_system_.system_context().elements<CommitmentLP>()) {
    if (!cm.targets_generator()) {
      continue;
    }
    const auto idx =
        static_cast<std::size_t>(m_system_.element_index(cm.generator_sid()));
    if (idx < m_gen_cmts_.size()) {
      m_gen_cmts_[idx].push_back(&cm);
    }
  }
  for (const auto& d : m_system_.elements<DemandLP>()) {
    m_dems_.push_back(&d);
    m_dem_bus_.push_back(bus_index(d.bus_sid()));
  }
  return resolve_contingencies();
}

CorrectiveLimit CorrectiveBuilder::limit_of(std::size_t li,
                                            ContingencyRating rating,
                                            const ScenarioLP& scenario,
                                            const StageLP& stage,
                                            BlockUid buid) const
{
  const auto& line = *m_lines_[li];
  const auto su = stage.uid();
  const auto finite_or = [](double v)
  { return v < LinearProblem::DblMax ? v : kInf; };
  const auto normal = line.normal_limit(scenario, stage, buid);
  const auto pick = [&](bool fwd) -> double
  {
    const auto ste = fwd ? line.param_ste_rating_ab(su, buid)
                         : line.param_ste_rating_ba(su, buid);
    const auto lte = fwd ? line.param_lte_rating_ab(su, buid)
                         : line.param_lte_rating_ba(su, buid);
    if (rating == ContingencyRating::ste && ste) {
      return *ste;
    }
    if (rating != ContingencyRating::normal && lte) {
      return *lte;
    }
    if (normal) {
      return finite_or(fwd ? normal->first : normal->second);
    }
    return kInf;
  };
  return {.ab = pick(true), .ba = pick(false)};
}

std::expected<void, Error> CorrectiveBuilder::build_block(
    const ScenarioLP& scenario, const StageLP& stage, const BlockLP& block)
{
  const auto buid = block.uid();
  const auto suid = stage.uid();
  const auto& opts = m_system_.options();
  auto& li = m_system_.linear_interface();
  const auto& sc = scenario;
  const auto& st = stage;

  // A bus inactive in this stage has no balance row (`BusLP::add_to_lp`
  // builds nothing) and no element built on it: it gets no
  // post-outage KCL row and no price record.
  std::vector<bool> bus_on(m_buses_.size(), false);
  for (std::size_t n = 0; n < m_buses_.size(); ++n) {
    bus_on[n] = m_buses_[n]->is_active(st);
  }

  std::vector<bool> in_service(m_lines_.size(), false);
  std::vector<double> b_phys(m_lines_.size(), 0.0);
  Dsu base_dsu(static_cast<int>(m_buses_.size()));
  for (std::size_t li_idx = 0; li_idx < m_lines_.size(); ++li_idx) {
    const auto& l = *m_lines_[li_idx];
    if (m_bus_a_[li_idx] < 0 || m_bus_b_[li_idx] < 0 || l.is_loop()
        || !l.is_active(st) || !l.is_in_service(sc, st, buid)
        || base_flow_terms(l, sc, st, buid).empty())
    {
      continue;
    }
    const auto kind = l.kvl_kind(suid, opts);
    if (kind == LineKvlKind::ac) {
      b_phys[li_idx] = b_phys_of(li_idx, suid);
      in_service[li_idx] = b_phys[li_idx] != 0.0;
    }
    if (kind == LineKvlKind::ac || kind == LineKvlKind::tie) {
      base_dsu.unite(m_bus_a_[li_idx], m_bus_b_[li_idx]);
    }
  }
  const auto count_roots = [](const Dsu& dsu, int n)
  {
    std::set<int> roots;
    for (int i = 0; i < n; ++i) {
      roots.insert(dsu.find(i));
    }
    return static_cast<int>(roots.size());
  };
  const int base_islands =
      count_roots(base_dsu, static_cast<int>(m_buses_.size()));

  // Zero-impedance ties merge their endpoint angles into one electrical
  // node; AC lines do NOT (they only merge islands in `base_dsu`).
  Dsu tie_dsu(static_cast<int>(m_buses_.size()));
  for (std::size_t li_idx = 0; li_idx < m_lines_.size(); ++li_idx) {
    const auto& l = *m_lines_[li_idx];
    if (m_bus_a_[li_idx] >= 0 && m_bus_b_[li_idx] >= 0 && !l.is_loop()
        && l.is_active(st) && l.is_in_service(sc, st, buid)
        && l.kvl_kind(suid, opts) == LineKvlKind::tie)
    {
      // The base row is θ_b − θ_a = −φ.  One angle for both buses cannot
      // hold it, and the post-outage flows are absolute (C84), so they
      // would lose the shift.
      if (l.is_controllable_pst()
          || l.param_phase_shift_deg(suid).value_or(0.0) != 0.0)
      {
        return std::unexpected(Error {
            .code = ErrorCode::InvalidInput,
            .message = std::format(
                "contingency_mode = 'corrective': line '{}' is a "
                "zero-impedance tie with a phase shift, which merges its "
                "buses into one angle; give the line its reactance or "
                "remove the shift",
                l.line().name),
        });
      }
      tie_dsu.unite(m_bus_a_[li_idx], m_bus_b_[li_idx]);
    }
  }

  const bool with_window = m_cfg_.corrective_minutes > 0.0;
  const double window_h = m_cfg_.corrective_minutes / 60.0;
  std::unique_ptr<ptdf::PtdfNetwork> ptdf_net;
  std::vector<int> ptdf_branch(m_lines_.size(), -1);
  if (with_window) {
    std::vector<ptdf::Branch> branches;
    for (std::size_t li_idx = 0; li_idx < m_lines_.size(); ++li_idx) {
      if (!in_service[li_idx]) {
        continue;
      }
      const int a = tie_dsu.find(m_bus_a_[li_idx]);
      const int b = tie_dsu.find(m_bus_b_[li_idx]);
      if (a == b) {
        continue;
      }
      if (b_phys[li_idx] < 0.0) {
        return std::unexpected(Error {
            .code = ErrorCode::InvalidInput,
            .message = std::format(
                "contingency_corrective_minutes > 0: line '{}' has negative "
                "series reactance, not supported by the immediate LODF check",
                m_lines_[li_idx]->line().name),
        });
      }
      ptdf_branch[li_idx] = static_cast<int>(branches.size());
      branches.push_back({.from = a, .to = b, .b = b_phys[li_idx]});
    }
    std::vector<int> refs;
    refs.reserve(m_pref_refs_.size());
    for (const int r : m_pref_refs_) {
      refs.push_back(tie_dsu.find(r));
    }
    auto net = ptdf::PtdfNetwork::build(
        static_cast<int>(m_buses_.size()), std::move(branches), refs);
    if (!net) {
      return std::unexpected(Error {
          .code = ErrorCode::SolverError,
          .message =
              std::format("corrective immediate topology: {}", net.error()),
      });
    }
    ptdf_net = std::make_unique<ptdf::PtdfNetwork>(std::move(*net));
  }

  std::map<std::size_t, GenBlockCols> gen_cols;
  for (std::size_t gi = 0; gi < m_gens_.size(); ++gi) {
    const auto& gcols = m_gens_[gi]->lookup_generation_cols(sc, st);
    if (const auto it = gcols.find(buid); it != gcols.end()) {
      gen_cols.emplace(
          gi,
          GenBlockCols {
              .g0 = it->second,
              .inj =
                  1.0 - m_gens_[gi]->param_lossfactor(suid, buid).value_or(0.0),
          });
    }
  }
  std::map<std::size_t, DemBlockCols> dem_cols;
  for (std::size_t di = 0; di < m_dems_.size(); ++di) {
    auto served = m_dems_[di]->served_load_terms(sc, st, buid);
    if (!served.cols.empty()) {
      dem_cols.emplace(
          di,
          DemBlockCols {
              .d0 = std::move(served.cols),
              .offset = served.offset,
              .lmax = std::max(
                  0.0, m_dems_[di]->block_lmax_at(sc, st, buid).value_or(0.0)),
              .draw =
                  1.0 + m_dems_[di]->param_lossfactor(suid, buid).value_or(0.0),
          });
    }
  }
  for (const auto& rp : m_system_.elements<ReserveProvisionLP>()) {
    if (!rp.is_active(st)) {
      continue;
    }
    const auto up = rp.lookup_up_provision_col(sc, st, buid);
    const auto dn = rp.lookup_dn_provision_col(sc, st, buid);
    if (!up && !dn) {
      continue;
    }
    if (rp.has_demand()) {
      const auto idx = m_system_.element_index(*rp.demand_index());
      if (const auto it = dem_cols.find(idx); it != dem_cols.end()) {
        if (up) {
          it->second.up.push_back(*up);
        }
        if (dn) {
          it->second.dn.push_back(*dn);
        }
      }
    } else {
      const auto idx = m_system_.element_index(rp.generator_sid());
      if (const auto it = gen_cols.find(idx); it != gen_cols.end()) {
        if (up) {
          it->second.up.push_back(*up);
          if (rp.offline()) {
            it->second.up_off.push_back(*up);
          }
        }
        if (dn) {
          it->second.dn.push_back(*dn);
        }
      }
    }
  }

  const double scale_theta = std::max(1e-9, opts.scale_theta());
  const double theta_bound = opts.theta_max();
  const auto cname = Contingency::class_name.full_name();

  for (std::size_t ci = 0; ci < m_ctg_.size(); ++ci) {
    const auto& ctg = m_ctg_[ci];
    if (!ctg_active(ctg, st)) {
      continue;
    }
    std::vector<std::size_t> out_lines;
    for (const auto li_idx : ctg.lines) {
      if (in_service[li_idx]) {
        out_lines.push_back(li_idx);
      }
    }
    if (!ctg.lines.empty() && out_lines.empty()) {
      continue;
    }
    std::vector<std::size_t> out_gens;
    for (const auto gi : ctg.gens) {
      if (gen_cols.contains(gi)) {
        out_gens.push_back(gi);
      }
    }
    if (!ctg.gens.empty() && out_gens.empty()) {
      continue;
    }

    Dsu post_dsu = base_dsu;
    bool shed_islanding = false;
    if (!out_lines.empty()) {
      post_dsu = Dsu(static_cast<int>(m_buses_.size()));
      const std::set<std::size_t> out_set(out_lines.begin(), out_lines.end());
      for (std::size_t li_idx = 0; li_idx < m_lines_.size(); ++li_idx) {
        const auto& l = *m_lines_[li_idx];
        if (m_bus_a_[li_idx] < 0 || m_bus_b_[li_idx] < 0 || l.is_loop()
            || !l.is_active(st) || !l.is_in_service(sc, st, buid)
            || base_flow_terms(l, sc, st, buid).empty()
            || out_set.contains(li_idx))
        {
          continue;
        }
        const auto kind = l.kvl_kind(suid, opts);
        if (kind == LineKvlKind::ac || kind == LineKvlKind::tie) {
          post_dsu.unite(m_bus_a_[li_idx], m_bus_b_[li_idx]);
        }
      }
      const int post_islands =
          count_roots(post_dsu, static_cast<int>(m_buses_.size()));
      if (post_islands > base_islands) {
        if (m_cfg_.islanding == ContingencyIslanding::shed) {
          shed_islanding = true;
        } else if (m_cfg_.islanding == ContingencyIslanding::error) {
          return std::unexpected(Error {
              .code = ErrorCode::InvalidInput,
              .message = std::format(
                  "Contingency '{}' splits an island (stage {}, block {}); "
                  "contingency_islanding = error",
                  ctg.name,
                  suid,
                  buid),
          });
        }
        if (m_cfg_.islanding != ContingencyIslanding::shed) {
          if (m_islanding_
                  .try_emplace(std::pair {static_cast<int>(suid), ci}, 1)
                  .second)
          {
            SPDLOG_WARN(
                "Contingency '{}' splits an island in stage {} (block {} "
                "and alike): skipped (contingency_islanding = skip)",
                ctg.name,
                suid,
                buid);
          }
          continue;
        }
      }
    }

    std::shared_ptr<const ptdf::Glodf> glodf;
    std::map<std::size_t, std::vector<double>> gen_df;
    // `shed` islanding with τ > 0: the post-window KCL is built per island
    // (own reference angle, own reserves, shed / spill slacks), but the
    // immediate (t = 0+) check is skipped for this outage — the LODF of
    // an islanding outage set is undefined (the cut branches' flow has no
    // parallel path) and the island's frequency response is not modelled.
    bool immediate_check = with_window;
    if (with_window) {
      std::vector<int> out_br;
      for (const auto li_out : out_lines) {
        if (ptdf_branch[li_out] >= 0) {
          out_br.push_back(ptdf_branch[li_out]);
        }
      }
      if (!out_br.empty()) {
        auto g = ptdf_net->glodf(out_br);
        if (!g) {
          return std::unexpected(Error {
              .code = ErrorCode::SolverError,
              .message =
                  std::format("corrective immediate LODF: {}", g.error()),
          });
        }
        if ((*g)->islanding) {
          if (!shed_islanding) {
            continue;
          }
          immediate_check = false;
          if (m_shed_no_immediate_.insert(ci).second) {
            SPDLOG_WARN(
                "Contingency '{}' splits an island (stage {}, block {} and "
                "alike): contingency_islanding = shed balances each island "
                "after the window; the immediate STE check is skipped for "
                "it",
                ctg.name,
                suid,
                buid);
          }
        } else {
          glodf = std::move(*g);
        }
      }
      std::vector<double> inj(m_buses_.size(), 0.0);
      const std::vector<std::size_t> no_gens {};
      for (const auto gi : immediate_check ? out_gens : no_gens) {
        std::ranges::fill(inj, 0.0);
        // the tie root is the only node of the merged buses in the network
        inj[static_cast<std::size_t>(tie_dsu.find(m_gen_bus_[gi]))] = -1.0;
        auto th = ptdf_net->angles(inj);
        if (!th) {
          return std::unexpected(Error {
              .code = ErrorCode::SolverError,
              .message =
                  std::format("corrective immediate angles: {}", th.error()),
          });
        }
        std::vector<double> df(m_lines_.size(), 0.0);
        for (std::size_t m = 0; m < m_lines_.size(); ++m) {
          if (ptdf_branch[m] >= 0) {
            const auto& br =
                ptdf_net->branches()[static_cast<std::size_t>(ptdf_branch[m])];
            df[m] = br.b
                * ((*th)[static_cast<std::size_t>(br.from)]
                   - (*th)[static_cast<std::size_t>(br.to)]);
          }
        }
        gen_df.emplace(gi, std::move(df));
      }
    }

    const auto ctx_of = [&](int elem_uid)
    { return make_block_context(sc.uid(), suid, buid, elem_uid); };

    // One reference bus per post-contingency island; its tie-component is
    // pinned to angle 0.  Every other tie-component gets its own angle.
    std::set<int> ref_ties;
    for (const auto& comp : post_dsu.components()) {
      int ref = comp.front();
      for (const int r : m_pref_refs_) {
        if (post_dsu.find(r) == post_dsu.find(comp.front())) {
          ref = r;
          break;
        }
      }
      ref_ties.insert(tie_dsu.find(ref));
    }
    std::vector<std::optional<ColIndex>> th_col(m_buses_.size());
    std::map<int, ColIndex> comp_col;
    for (std::size_t n = 0; n < m_buses_.size(); ++n) {
      const int root = tie_dsu.find(static_cast<int>(n));
      if (ref_ties.contains(root)) {
        continue;
      }
      if (const auto it = comp_col.find(root); it != comp_col.end()) {
        th_col[n] = it->second;
        continue;
      }
      // Post-flatten `LinearInterface::add_col` takes raw LP bounds (it
      // does not divide by `col.scale` as `LinearProblem::flatten` does),
      // so the physical ±theta_bound becomes ±theta_bound / col.scale.
      const auto col = li.add_col(SparseCol {
          .lowb = -theta_bound * scale_theta,
          .uppb = +theta_bound * scale_theta,
          .cost = 0.0,
          .scale = 1.0 / scale_theta,
          .class_name = cname,
          .variable_name = "theta",
          .variable_uid = ctg.uid,
          .context = ctx_of(static_cast<int>(m_buses_[n]->uid())),
      });
      comp_col.emplace(root, col);
      th_col[n] = col;
      ++m_cols_added_;
    }

    std::map<std::size_t, ColIndex> dg_col;
    std::map<std::size_t, ColIndex> dd_col;
    const auto sum_cols = [&](const std::vector<ColIndex>& cols, double sgn)
    {
      std::vector<std::pair<ColIndex, double>> out;
      out.reserve(cols.size());
      for (const auto& c : cols) {
        out.emplace_back(c, sgn);
      }
      return out;
    };
    const auto add_coupling_row =
        [&](std::string_view lname,
            int elem_uid,
            double lowb,
            double uppb,
            std::span<const std::pair<ColIndex, double>> terms)
    {
      SparseRow row {
          .lowb = lowb,
          .uppb = uppb,
          .class_name = cname,
          .constraint_name = lname,
          .variable_uid = ctg.uid,
          .context = ctx_of(elem_uid),
      };
      for (const auto& [c, k] : terms) {
        row[c] += k;
      }
      std::ignore = queue_row(std::move(row));
    };

    for (const auto& [gi, gc] : gen_cols) {
      if (std::ranges::contains(out_gens, gi)) {
        m_redispatch_.push_back(RedispatchRecord {
            .scenario = &sc,
            .stage = &st,
            .block = &block,
            .ctg = ci,
            .is_gen = true,
            .elem = gi,
            .tripped = true,
            .p0_cols = {gc.g0},
        });
        continue;
      }
      if (gc.up.empty() && gc.dn.empty()) {
        continue;
      }
      const auto gen_uid = static_cast<int>(m_gens_[gi]->uid());
      const double pmax =
          std::max(0.0, m_gens_[gi]->param_pmax(suid, buid).value_or(0.0));
      const double bound = pmax > 0.0 ? pmax : 1e9;
      const auto col = li.add_col(SparseCol {
          .lowb = -bound,
          .uppb = +bound,
          .cost = 0.0,
          .class_name = cname,
          .variable_name = "redispatch_gen",
          .variable_uid = ctg.uid,
          .context = ctx_of(gen_uid),
      });
      dg_col.emplace(gi, col);
      ++m_cols_added_;
      // NTSyCS window: every active Commitment of the unit bounds the
      // movement (its ramp rows all hold in the base model, so the
      // tightest one binds), over the time the recourse has inside the
      // block, h = min(Δ_b, τ/60): a 5-minute block cannot be moved by
      // 15 minutes of ramp.  Offline (cold) reserve is delivered by a
      // start-up, not by the online ramp: its share x_off of the
      // recourse is capped by the start-up envelope
      // (`Commitment.startup_ramp`) and left out of the ramp row.
      std::optional<double> ramp_up;
      std::optional<double> ramp_dn;
      std::optional<double> startup_cap;
      const auto tighten =
          [](std::optional<double>& cur, std::optional<double> v)
      {
        if (v && *v >= 0.0 && std::isfinite(*v)) {
          cur = cur ? std::min(*cur, *v) : *v;
        }
      };
      if (with_window) {
        for (const auto* c : m_gen_cmts_[gi]) {
          if (c->is_active(st)) {
            tighten(ramp_up, c->ramp_up_at(suid, buid));
            tighten(ramp_dn, c->ramp_down_at(suid, buid));
            tighten(startup_cap, c->startup_ramp_at(suid, buid));
          }
        }
      }
      const double ramp_h = std::min(st.real_duration(block), window_h);
      std::optional<ColIndex> off_col;
      if (with_window && !gc.up_off.empty()) {
        off_col = li.add_col(SparseCol {
            .lowb = 0.0,
            .uppb = startup_cap.value_or(bound),
            .cost = 0.0,
            .class_name = cname,
            .variable_name = "redispatch_start",
            .variable_uid = ctg.uid,
            .context = ctx_of(gen_uid),
        });
        ++m_cols_added_;
        auto terms = sum_cols(gc.up_off, -1.0);
        terms.emplace_back(*off_col, 1.0);
        add_coupling_row("gen_start", gen_uid, -SparseRow::DblMax, 0.0, terms);
      }
      {
        // dg ≤ Σ online r_up + x_off   (x_off ≤ Σ offline r_up), or
        // dg ≤ Σ r_up without a window (reserve-only recourse).
        std::vector<std::pair<ColIndex, double>> terms {{col, 1.0}};
        for (const auto& c : gc.up) {
          if (!off_col || !std::ranges::contains(gc.up_off, c)) {
            terms.emplace_back(c, -1.0);
          }
        }
        if (off_col) {
          terms.emplace_back(*off_col, -1.0);
        }
        add_coupling_row("gen_up", gen_uid, -SparseRow::DblMax, 0.0, terms);
      }
      if (!gc.dn.empty()) {
        auto terms = sum_cols(gc.dn, 1.0);
        terms.emplace_back(col, 1.0);
        add_coupling_row("gen_dn", gen_uid, 0.0, SparseRow::DblMax, terms);
      } else {
        add_coupling_row("gen_dn",
                         gen_uid,
                         0.0,
                         SparseRow::DblMax,
                         std::array {std::pair {col, 1.0}});
      }
      if (ramp_up) {
        std::vector<std::pair<ColIndex, double>> terms {{col, 1.0}};
        if (off_col) {
          terms.emplace_back(*off_col, -1.0);
        }
        add_coupling_row("gen_ramp_up",
                         gen_uid,
                         -SparseRow::DblMax,
                         *ramp_up * ramp_h,
                         terms);
      }
      if (ramp_dn) {
        add_coupling_row("gen_ramp_dn",
                         gen_uid,
                         -*ramp_dn * ramp_h,
                         SparseRow::DblMax,
                         std::array {std::pair {col, 1.0}});
      }
      m_redispatch_.push_back(RedispatchRecord {
          .scenario = &sc,
          .stage = &st,
          .block = &block,
          .ctg = ci,
          .is_gen = true,
          .elem = gi,
          .p0_cols = {gc.g0},
          .delta = col,
          .up = gc.up,
          .dn = gc.dn,
      });
    }

    for (const auto& [di, dc] : dem_cols) {
      if (dc.up.empty() && dc.dn.empty()) {
        continue;
      }
      const auto dem_uid = static_cast<int>(m_dems_[di]->uid());
      const double bound =
          dc.lmax > 0.0 && dc.lmax < LinearProblem::DblMax ? dc.lmax : 1e9;
      const auto col = li.add_col(SparseCol {
          .lowb = -bound,
          .uppb = +bound,
          .cost = 0.0,
          .class_name = cname,
          .variable_name = "redispatch_load",
          .variable_uid = ctg.uid,
          .context = ctx_of(dem_uid),
      });
      dd_col.emplace(di, col);
      ++m_cols_added_;
      if (!dc.up.empty()) {
        auto terms = sum_cols(dc.up, -1.0);
        terms.emplace_back(col, -1.0);
        add_coupling_row("load_up", dem_uid, -SparseRow::DblMax, 0.0, terms);
      } else {
        add_coupling_row("load_up",
                         dem_uid,
                         -SparseRow::DblMax,
                         0.0,
                         std::array {std::pair {col, -1.0}});
      }
      if (!dc.dn.empty()) {
        auto terms = sum_cols(dc.dn, -1.0);
        terms.emplace_back(col, 1.0);
        add_coupling_row("load_dn", dem_uid, -SparseRow::DblMax, 0.0, terms);
      } else {
        add_coupling_row("load_dn",
                         dem_uid,
                         -SparseRow::DblMax,
                         0.0,
                         std::array {std::pair {col, 1.0}});
      }
      m_redispatch_.push_back(RedispatchRecord {
          .scenario = &sc,
          .stage = &st,
          .block = &block,
          .ctg = ci,
          .is_gen = false,
          .elem = di,
          .p0_cols = dc.d0,
          .p0_offset = dc.offset,
          .delta = col,
          .up = dc.up,
          .dn = dc.dn,
      });
    }

    // Post-contingency KCL per tie-component, using gtopt's bus-balance
    // sign convention (gen − load − outflow = 0) so pi_{n,k} and pi_{0,n}
    // share the same sign.  It starts from the base balance rows of the
    // component, so every injection and withdrawal of the base case (units,
    // load, batteries, line losses, compressor motors, ...) stays at its
    // base value; then the base flows give way to the post-outage ones,
    // the tripped units go and the recourse comes in.
    std::map<int, RowIndex> comp_kcl_row;
    std::map<int, std::map<ColIndex, double>> kcl_coef;
    std::map<int, double> kcl_rhs;
    for (std::size_t n = 0; n < m_buses_.size(); ++n) {
      const auto* base = m_buses_[n]->balance_terms(sc, st, buid);
      if (base == nullptr) {
        continue;  // inactive bus
      }
      const int r = tie_dsu.find(static_cast<int>(n));
      for (const auto& [c, k] : base->terms) {
        kcl_coef[r][c] += k;
      }
      kcl_rhs[r] += base->rhs;
    }
    for (std::size_t li_idx = 0; li_idx < m_lines_.size(); ++li_idx) {
      const auto& l = *m_lines_[li_idx];
      if (m_bus_a_[li_idx] < 0 || m_bus_b_[li_idx] < 0 || l.is_loop()
          || !l.is_active(st) || !l.is_in_service(sc, st, buid))
      {
        continue;
      }
      const auto base_flow = base_flow_terms(l, sc, st, buid);
      if (base_flow.empty()) {
        continue;
      }
      const int a = m_bus_a_[li_idx];
      const int b = m_bus_b_[li_idx];
      const int ra = tie_dsu.find(a);
      const int rb = tie_dsu.find(b);
      // Take the net base flow out of both balances.  What the row still
      // holds of the line are its base losses, at the ends they were
      // booked at; those of a tripped line stay too (its flow moves to
      // the others, whose own losses rise).
      for (const auto& [c, k] : base_flow) {
        kcl_coef[ra][c] += k;
        kcl_coef[rb][c] -= k;
      }
      if (std::ranges::contains(out_lines, li_idx)) {
        continue;
      }
      if (l.kvl_kind(suid, opts) != LineKvlKind::ac) {
        if (l.kvl_kind(suid, opts) == LineKvlKind::tie || ra == rb) {
          continue;
        }
        const auto lim =
            limit_of(li_idx, ContingencyRating::normal, sc, st, buid);
        const double up = std::isfinite(lim.ab) ? lim.ab : 1e9;
        const double dn = std::isfinite(lim.ba) ? lim.ba : 1e9;
        const auto fcol = li.add_col(SparseCol {
            .lowb = -dn,
            .uppb = up,
            .cost = 0.0,
            .class_name = cname,
            .variable_name = "dc_flow",
            .variable_uid = ctg.uid,
            .context = ctx_of(static_cast<int>(l.uid())),
        });
        ++m_cols_added_;
        kcl_coef[ra][fcol] -= 1.0;
        kcl_coef[rb][fcol] += 1.0;
        continue;
      }
      if (!in_service[li_idx] || ra == rb) {
        continue;
      }
      const double b_lp = b_phys[li_idx];
      if (th_col[static_cast<std::size_t>(a)]) {
        kcl_coef[ra][*th_col[static_cast<std::size_t>(a)]] -= b_lp;
        kcl_coef[rb][*th_col[static_cast<std::size_t>(a)]] += b_lp;
      }
      if (th_col[static_cast<std::size_t>(b)]) {
        kcl_coef[ra][*th_col[static_cast<std::size_t>(b)]] += b_lp;
        kcl_coef[rb][*th_col[static_cast<std::size_t>(b)]] -= b_lp;
      }
      // the shift keeps its base value (outflow at a, inflow at b)
      const auto shift = phase_shift_of(li_idx, b_lp, sc, st, buid);
      kcl_rhs[ra] += shift.shift_mw;
      kcl_rhs[rb] -= shift.shift_mw;
      if (shift.alpha) {
        kcl_coef[ra][*shift.alpha] += shift.b_alpha;
        kcl_coef[rb][*shift.alpha] -= shift.b_alpha;
      }
    }
    for (const auto& [gi, gc] : gen_cols) {
      const int r = tie_dsu.find(m_gen_bus_[gi]);
      if (std::ranges::contains(out_gens, gi)) {
        kcl_coef[r].erase(gc.g0);  // the tripped unit injects 0
      } else if (const auto it = dg_col.find(gi); it != dg_col.end()) {
        kcl_coef[r][it->second] += gc.inj;
      }
    }
    for (const auto& [di, dc] : dem_cols) {
      if (const auto it = dd_col.find(di); it != dd_col.end()) {
        kcl_coef[tie_dsu.find(m_dem_bus_[di])][it->second] -= dc.draw;
      }
    }
    // `contingency_islanding = shed`: each island balances with its own
    // reserves; any residual deficit is unserved energy priced at
    // `demand_fail_cost` (injected into the island's reference KCL).
    if (shed_islanding) {
      std::set<int> shed_refs;
      for (const auto& comp : post_dsu.components()) {
        int ref = comp.front();
        for (const int r : m_pref_refs_) {
          if (post_dsu.find(r) == post_dsu.find(comp.front())) {
            ref = r;
            break;
          }
        }
        shed_refs.insert(tie_dsu.find(ref));
      }
      const double shed_cost =
          CostHelper::block_ecost(sc, st, block, opts.demand_fail_cost());
      // An island with more must-run output than load (pmin, no down
      // reserve) needs the opposite slack: `island_spill` sheds surplus
      // generation (generator tripping).  Priced like the base balance
      // treats oversupply: free under `allow_oversupply`, else at
      // `demand_fail_cost` like the deficit.
      const double spill_cost = opts.allow_oversupply() ? 0.0 : shed_cost;
      for (const int t_root : shed_refs) {
        const auto bus_ctx = ctx_of(static_cast<int>(
            m_buses_[static_cast<std::size_t>(t_root)]->uid()));
        const auto scol = li.add_col(SparseCol {
            .cost = shed_cost,
            .class_name = cname,
            .variable_name = "island_shed",
            .variable_uid = ctg.uid,
            .context = bus_ctx,
        });
        const auto pcol = li.add_col(SparseCol {
            .cost = spill_cost,
            .class_name = cname,
            .variable_name = "island_spill",
            .variable_uid = ctg.uid,
            .context = bus_ctx,
        });
        m_cols_added_ += 2;
        kcl_coef[t_root][scol] += 1.0;
        kcl_coef[t_root][pcol] -= 1.0;
      }
    }

    for (const auto& comp : tie_dsu.components()) {
      const int root = comp.front();
      if (std::ranges::none_of(
              comp, [&](int n) { return bus_on[static_cast<std::size_t>(n)]; }))
      {
        continue;
      }
      SparseRow row {
          .class_name = cname,
          .constraint_name = "balance",
          .variable_uid = ctg.uid,
          .context = ctx_of(static_cast<int>(
              m_buses_[static_cast<std::size_t>(root)]->uid())),
      };
      if (const auto it = kcl_coef.find(root); it != kcl_coef.end()) {
        for (const auto& [c, k] : it->second) {
          if (std::abs(k) > kCorrectiveZeroCoef) {
            row[c] = k;
          }
        }
      }
      const auto rit = kcl_rhs.find(root);
      row.equal(rit != kcl_rhs.end() ? rit->second : 0.0);
      comp_kcl_row.emplace(root, queue_row(std::move(row)));
    }

    for (std::size_t n = 0; n < m_buses_.size(); ++n) {
      const auto kit = comp_kcl_row.find(tie_dsu.find(static_cast<int>(n)));
      const auto pi0 = bus_on[n] ? m_buses_[n]->lookup_balance_row(sc, st, buid)
                                 : std::nullopt;
      if (!pi0 || kit == comp_kcl_row.end()) {
        continue;
      }
      const auto key = std::tuple {Uid {sc.uid()}, Uid {suid}, Uid {buid}, n};
      auto [it, inserted] = m_price_idx_.try_emplace(key, m_prices_.size());
      if (inserted) {
        m_prices_.push_back(PriceRecord {
            .scenario = &sc,
            .stage = &st,
            .block = &block,
            .bus = n,
            .pi0_row = *pi0,
        });
      }
      m_prices_[it->second].pi_k_rows.push_back(kit->second);
    }

    const auto add_flow_slacks = [&](SparseRow& row,
                                     FlowRecord& rec,
                                     int line_uid,
                                     std::string_view up_name,
                                     std::string_view dn_name)
    {
      if (ctg.penalty <= 0.0) {
        return;
      }
      const double cost = CostHelper::block_ecost(sc, st, block, ctg.penalty);
      if (std::isfinite(rec.limit.ab)) {
        rec.slack_up = li.add_col(SparseCol {
            .cost = cost,
            .class_name = cname,
            .variable_name = up_name,
            .variable_uid = ctg.uid,
            .context = ctx_of(line_uid),
        });
        row[*rec.slack_up] = -1.0;
        ++m_cols_added_;
      }
      if (std::isfinite(rec.limit.ba)) {
        rec.slack_dn = li.add_col(SparseCol {
            .cost = cost,
            .class_name = cname,
            .variable_name = dn_name,
            .variable_uid = ctg.uid,
            .context = ctx_of(line_uid),
        });
        row[*rec.slack_dn] = 1.0;
        ++m_cols_added_;
      }
    };

    // NTSyCS Art. 5-30: immediate (t = 0+) post-outage flows before the
    // recourse acts, within the STE rating (C81 with tripped-unit shift).
    if (immediate_check) {
      for (std::size_t li_idx = 0; li_idx < m_lines_.size(); ++li_idx) {
        const int bm = ptdf_branch[li_idx];
        if (!in_service[li_idx] || bm < 0
            || std::ranges::contains(out_lines, li_idx)
            || !is_monitored(li_idx, ctg))
        {
          continue;
        }
        const auto lim = limit_of(li_idx, ctg.rating, sc, st, buid);
        if (!std::isfinite(lim.ab) && !std::isfinite(lim.ba)) {
          continue;
        }
        FlowRecord rec {
            .scenario = &sc,
            .stage = &st,
            .block = &block,
            .ctg = ci,
            .line = li_idx,
            .immediate = true,
            .limit = lim,
            .pre_terms = base_flow_terms(*m_lines_[li_idx], sc, st, buid),
        };
        std::map<ColIndex, double> coef;
        for (const auto& [c, k] : rec.pre_terms) {
          coef[c] += k;
        }
        if (glodf) {
          for (const auto li_out : out_lines) {
            const int bj = ptdf_branch[li_out];
            if (bj < 0) {
              continue;
            }
            const auto it = std::ranges::lower_bound(glodf->outaged, bj);
            if (it == glodf->outaged.end() || *it != bj) {
              continue;
            }
            const double gm = glodf->at(
                bm, static_cast<std::size_t>(it - glodf->outaged.begin()));
            if (gm == 0.0) {
              continue;
            }
            for (const auto& [c, k] :
                 base_flow_terms(*m_lines_[li_out], sc, st, buid))
            {
              coef[c] += gm * k;
            }
          }
        }
        for (const auto& [gi, df] : gen_df) {
          const auto gc = gen_cols.find(gi);
          if (gc == gen_cols.end() || df[li_idx] == 0.0) {
            continue;
          }
          // The tripped unit injected (1 − lossfactor)·p_h.
          coef[gc->second.g0] += df[li_idx] * gc->second.inj;
        }
        SparseRow row {
            .lowb = std::isfinite(lim.ba) ? -lim.ba : -SparseRow::DblMax,
            .uppb = std::isfinite(lim.ab) ? lim.ab : SparseRow::DblMax,
            .class_name = cname,
            .constraint_name = "ste_flow",
            .variable_uid = ctg.uid,
            .context = ctx_of(static_cast<int>(m_lines_[li_idx]->uid())),
        };
        for (const auto& [c, k] : coef) {
          if (k != 0.0) {
            row[c] += k;
            rec.post_terms.emplace_back(c, k);
          }
        }
        add_flow_slacks(row,
                        rec,
                        static_cast<int>(m_lines_[li_idx]->uid()),
                        "ste_slackp",
                        "ste_slackn");
        rec.row = queue_row(std::move(row));
        m_flows_.push_back(std::move(rec));
      }
    }

    // Post-contingency monitored line ratings after the recourse window.
    for (std::size_t li_idx = 0; li_idx < m_lines_.size(); ++li_idx) {
      if (!in_service[li_idx] || std::ranges::contains(out_lines, li_idx)
          || !is_monitored(li_idx, ctg))
      {
        continue;
      }
      const auto lim = limit_of(li_idx, ctg.post_rating, sc, st, buid);
      if (!std::isfinite(lim.ab) && !std::isfinite(lim.ba)) {
        continue;
      }
      const int a = m_bus_a_[li_idx];
      const int b = m_bus_b_[li_idx];
      const double b_lp = b_phys[li_idx];
      const auto shift = phase_shift_of(li_idx, b_lp, sc, st, buid);
      SparseRow row {
          .lowb = std::isfinite(lim.ba) ? -lim.ba - shift.shift_mw
                                        : -SparseRow::DblMax,
          .uppb = std::isfinite(lim.ab) ? lim.ab - shift.shift_mw
                                        : SparseRow::DblMax,
          .class_name = cname,
          .constraint_name = "flow",
          .variable_uid = ctg.uid,
          .context = ctx_of(static_cast<int>(m_lines_[li_idx]->uid())),
      };
      FlowRecord rec {
          .scenario = &sc,
          .stage = &st,
          .block = &block,
          .ctg = ci,
          .line = li_idx,
          .immediate = false,
          .limit = lim,
          .b_lp = b_lp,
          .shift_mw = shift.shift_mw,
          .b_alpha = shift.b_alpha,
          .alpha = shift.alpha,
          .th_a = th_col[static_cast<std::size_t>(a)],
          .th_b = th_col[static_cast<std::size_t>(b)],
          .pre_terms = base_flow_terms(*m_lines_[li_idx], sc, st, buid),
      };
      if (rec.th_a) {
        row[*rec.th_a] += b_lp;
      }
      if (rec.th_b) {
        row[*rec.th_b] -= b_lp;
      }
      if (rec.alpha) {
        row[*rec.alpha] -= rec.b_alpha;
      }
      add_flow_slacks(row,
                      rec,
                      static_cast<int>(m_lines_[li_idx]->uid()),
                      "slackp",
                      "slackn");
      rec.row = queue_row(std::move(row));
      m_flows_.push_back(std::move(rec));
    }
    flush_rows();
  }
  flush_rows();
  return {};
}

std::expected<ContingencyStats, Error> CorrectiveBuilder::build_and_solve(
    const SolverOptions& solver_options)
{
  ContingencyStats stats;
  stats.contingencies = static_cast<int>(m_ctg_.size());
  stats.monitored = static_cast<int>(std::ranges::count(m_monitored_, true));
  if (m_ctg_.empty()) {
    return stats;
  }

  // Monolithic runs without boundary cuts leave the LP in `Building`, where
  // `add_row` passes coefficients through raw (no `col.scale` composition).
  // The corrective angle columns carry `scale = 1 / scale_theta`, so freeze
  // the base-row count before adding rows to route them through
  // `compose_physical_row` (never overwrite an existing base count when
  // boundary cuts are loaded).
  auto& li = m_system_.linear_interface();
  if (li.phase() == LinearInterface::LiPhase::Building) {
    li.save_base_numrows();
  }

  for (const auto& scenario : m_system_.scene().scenarios()) {
    for (const auto& stage : m_system_.phase().stages()) {
      for (const auto& block : stage.blocks()) {
        if (auto b = build_block(scenario, stage, block); !b) {
          return std::unexpected(std::move(b.error()));
        }
      }
    }
  }
  stats.rows_added = m_rows_added_;

  SolverOptions warm = solver_options;
  if (m_rows_added_ > 5000) {
    // Large corrective batch: warm-starting dual simplex from the
    // pre-contingency basis leaves O(rows) infeasible slacks and stalls
    // on zero-cost recourse degeneracy.  Default to a cold barrier solve
    // with primal crossover (recovers a vertex basis for the KCL duals)
    // unless the caller pinned a specific algorithm.
    if (warm.algorithm == LPAlgo::default_algo) {
      warm.algorithm = LPAlgo::barrier;
      warm.advanced_basis = false;
      warm.force_barrier_crossover = true;
    }
  } else {
    warm.algorithm = LPAlgo::dual;
  }
  auto result = m_system_.resolve(warm);
  if (!result) {
    auto err = std::move(result.error());
    err.message = std::format(
        "corrective contingency solve: {} (hard post-contingency rows may "
        "be infeasible: give contingency_penalty or ReserveZone.urcost)",
        err.message);
    return std::unexpected(std::move(err));
  }
  if (*result != 0) {
    return std::unexpected(Error {
        .code = ErrorCode::SolverError,
        .message = std::format(
            "corrective contingency solve: LP not optimal (status {})",
            *result),
    });
  }
  stats.rounds = 1;

  const auto sol = li.get_col_sol();
  const double tol = m_cfg_.tolerance;
  for (const auto& rec : m_flows_) {
    const double post = post_flow(rec, sol);
    const double slack = corrective_value(sol, rec.slack_up)
        + corrective_value(sol, rec.slack_dn);
    const double excess =
        std::max({0.0, post - rec.limit.ab, -rec.limit.ba - post}) - slack;
    if (excess > tol) {
      ++stats.residual_violations;
      stats.max_residual = std::max(stats.max_residual, excess);
    }
  }
  stats.islanding_skipped = static_cast<int>(m_islanding_.size());
  stats.converged = stats.residual_violations == 0;
  write_reports(stats);
  return stats;
}

double CorrectiveBuilder::post_flow(const FlowRecord& rec,
                                    ScaledView sol) noexcept
{
  double post = 0.0;
  if (rec.immediate) {
    for (const auto& [c, k] : rec.post_terms) {
      post += k * sol[c];
    }
    return post;
  }
  post += rec.shift_mw;
  if (rec.alpha) {
    post -= rec.b_alpha * sol[*rec.alpha];
  }
  if (rec.th_a) {
    post += rec.b_lp * sol[*rec.th_a];
  }
  if (rec.th_b) {
    post -= rec.b_lp * sol[*rec.th_b];
  }
  return post;
}

void CorrectiveBuilder::write_reports(const ContingencyStats& stats) const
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
  auto& li = m_system_.linear_interface();
  const auto sol = li.get_col_sol();
  const auto duals = li.get_row_dual();
  const auto sum_vals = [&](const std::vector<ColIndex>& cols)
  {
    double s = 0.0;
    for (const auto& c : cols) {
      s += sol[c];
    }
    return s;
  };

  CsvTable ftab {{
      {.name = "contingency", .kind = CsvKind::text},
      {.name = "line", .kind = CsvKind::text},
      {.name = "check", .kind = CsvKind::text},
      {.name = "pre_flow", .kind = CsvKind::number},
      {.name = "post_flow", .kind = CsvKind::number},
      {.name = "limit_ab", .kind = CsvKind::number},
      {.name = "limit_ba", .kind = CsvKind::number},
      {.name = "loading", .kind = CsvKind::number},
      {.name = "dual", .kind = CsvKind::number},
      {.name = "slack", .kind = CsvKind::number},
      {.name = "binding", .kind = CsvKind::number},
      {.name = "scenario", .kind = CsvKind::number},
      {.name = "stage", .kind = CsvKind::number},
      {.name = "block", .kind = CsvKind::number},
  }};
  for (const auto& rec : m_flows_) {
    double pre = 0.0;
    for (const auto& [c, k] : rec.pre_terms) {
      pre += k * sol[c];
    }
    const double post = post_flow(rec, sol);
    const double slack = corrective_value(sol, rec.slack_up)
        + corrective_value(sol, rec.slack_dn);
    const double cap = post >= 0.0 ? rec.limit.ab : rec.limit.ba;
    const double loading =
        std::isfinite(cap) && cap > 0.0 ? std::abs(post) / cap : kInf;
    const double cf =
        CostHelper::cost_factor(*rec.scenario, *rec.stage, *rec.block);
    const double dual = cf != 0.0 ? duals[rec.row] / cf : 0.0;
    ftab.add_row({
        m_ctg_[rec.ctg].name,
        m_lines_[rec.line]->line().name,
        rec.immediate ? "immediate" : "post_window",
        f6(pre),
        f6(post),
        f6(rec.limit.ab),
        f6(rec.limit.ba),
        f6(loading),
        std::format("{:.6g}", dual),
        f6(slack),
        std::isfinite(cap) && std::abs(post) >= cap - 1e-6 ? "1" : "0",
        num(rec.scenario->uid()),
        num(rec.stage->uid()),
        num(rec.block->uid()),
    });
  }
  if (auto w = ftab.write(dir / std::format("contingency_flows_{}.csv", tag));
      !w)
  {
    SPDLOG_WARN("corrective contingency flows: {}", w.error());
  }

  CsvTable rtab {{
      {.name = "contingency", .kind = CsvKind::text},
      {.name = "kind", .kind = CsvKind::text},
      {.name = "uid", .kind = CsvKind::number},
      {.name = "name", .kind = CsvKind::text},
      {.name = "tripped", .kind = CsvKind::number},
      {.name = "p0", .kind = CsvKind::number},
      {.name = "delta", .kind = CsvKind::number},
      {.name = "pk", .kind = CsvKind::number},
      {.name = "r_up", .kind = CsvKind::number},
      {.name = "r_dn", .kind = CsvKind::number},
      {.name = "scenario", .kind = CsvKind::number},
      {.name = "stage", .kind = CsvKind::number},
      {.name = "block", .kind = CsvKind::number},
  }};
  for (const auto& rec : m_redispatch_) {
    double p0 = rec.p0_offset;
    for (const auto& c : rec.p0_cols) {
      p0 += sol[c];
    }
    const double delta = corrective_value(sol, rec.delta);
    const Uid elem_uid =
        rec.is_gen ? m_gens_[rec.elem]->uid() : m_dems_[rec.elem]->uid();
    const std::string_view elem_name = rec.is_gen
        ? std::string_view {m_gens_[rec.elem]->object().name}
        : std::string_view {m_dems_[rec.elem]->object().name};
    rtab.add_row({
        m_ctg_[rec.ctg].name,
        rec.is_gen ? "generator" : "demand",
        num(elem_uid),
        std::string {elem_name},
        rec.tripped ? "1" : "0",
        f6(p0),
        f6(delta),
        f6(rec.tripped ? 0.0 : p0 + delta),
        f6(sum_vals(rec.up)),
        f6(sum_vals(rec.dn)),
        num(rec.scenario->uid()),
        num(rec.stage->uid()),
        num(rec.block->uid()),
    });
  }
  if (auto w = rtab.write(dir / std::format("redispatch_{}.csv", tag)); !w) {
    SPDLOG_WARN("corrective redispatch: {}", w.error());
  }

  CsvTable ptab {{
      {.name = "uid", .kind = CsvKind::number},
      {.name = "bus", .kind = CsvKind::text},
      {.name = "pi0", .kind = CsvKind::number},
      {.name = "ps", .kind = CsvKind::number},
      {.name = "pe", .kind = CsvKind::number},
      {.name = "scenario", .kind = CsvKind::number},
      {.name = "stage", .kind = CsvKind::number},
      {.name = "block", .kind = CsvKind::number},
  }};
  for (const auto& rec : m_prices_) {
    const double cf =
        CostHelper::cost_factor(*rec.scenario, *rec.stage, *rec.block);
    const double inv_cf = cf != 0.0 ? 1.0 / cf : 0.0;
    const double pi0 = duals[rec.pi0_row] * inv_cf;
    double ps = 0.0;
    for (const auto& r : rec.pi_k_rows) {
      ps += duals[r] * inv_cf;
    }
    ptab.add_row({
        num(m_buses_[rec.bus]->uid()),
        std::string {m_buses_[rec.bus]->object().name},
        std::format("{:.10g}", pi0),
        std::format("{:.10g}", ps),
        std::format("{:.10g}", pi0 + ps),
        num(rec.scenario->uid()),
        num(rec.stage->uid()),
        num(rec.block->uid()),
    });
  }
  if (auto w = ptab.write(dir / std::format("security_prices_{}.csv", tag)); !w)
  {
    SPDLOG_WARN("corrective security prices: {}", w.error());
  }

  CsvTable stab {{
      {.name = "mode", .kind = CsvKind::text},
      {.name = "window_min", .kind = CsvKind::number},
      {.name = "contingencies", .kind = CsvKind::number},
      {.name = "monitored", .kind = CsvKind::number},
      {.name = "rows_added", .kind = CsvKind::number},
      {.name = "islanding_skipped", .kind = CsvKind::number},
      {.name = "residual_violations", .kind = CsvKind::number},
      {.name = "max_residual_mw", .kind = CsvKind::number},
      {.name = "converged", .kind = CsvKind::number},
  }};
  stab.add_row({
      "corrective",
      f6(m_cfg_.corrective_minutes),
      num(stats.contingencies),
      num(stats.monitored),
      num(stats.rows_added),
      num(stats.islanding_skipped),
      num(stats.residual_violations),
      f6(stats.max_residual),
      stats.converged ? "1" : "0",
  });
  if (auto w = stab.write(dir / std::format("contingency_summary_{}.csv", tag));
      !w)
  {
    SPDLOG_WARN("corrective contingency summary: {}", w.error());
  }
}

}  // namespace

std::expected<ContingencyStats, Error> contingency_corrective_refine(
    SystemLP& system,
    const SolverOptions& solver_options,
    const ContingencyConfig& cfg)
{
  ContingencyStats stats;
  const auto& opts = system.options();
  if (opts.use_single_bus()) {
    SPDLOG_WARN(
        "corrective contingency: single-bus model, no network (skipped)");
    return stats;
  }
  if (opts.use_lindistflow()) {
    SPDLOG_WARN(
        "corrective contingency: DC network model required (skipped under "
        "network_model = lindistflow)");
    return stats;
  }
  const auto& li = system.linear_interface();
  // After a MIP solve the dual-recovery polish relaxes the backend's
  // integrality; `declared_integer_cols()` keeps the build-time record.
  if (li.has_integer_cols() || !li.declared_integer_cols().empty()) {
    return std::unexpected(Error {
        .code = ErrorCode::InvalidInput,
        .message = "contingency_mode = 'corrective' on a MIP (integer "
                   "columns) is not implemented yet; relax the integers "
                   "(e.g. Commitment.relax = true) or use 'report'",
    });
  }
  system.rebuild_collections_if_needed();
  CorrectiveBuilder builder(system, cfg);
  if (auto p = builder.prepare(); !p) {
    return std::unexpected(std::move(p.error()));
  }
  auto out = builder.build_and_solve(solver_options);
  if (!out) {
    return std::unexpected(std::move(out.error()));
  }
  if (out->contingencies == 0) {
    SPDLOG_INFO(
        "corrective contingency: no contingency (empty contingency_array "
        "and contingency_auto = none)");
  } else if (out->converged) {
    SPDLOG_INFO(
        "corrective contingency: {} contingencies x {} monitored lines, "
        "{} row(s), all post-contingency ratings satisfied",
        out->contingencies,
        out->monitored,
        out->rows_added);
  } else {
    SPDLOG_WARN(
        "corrective contingency: {} post-contingency violation(s) remain "
        "(max {:.3f} MW)",
        out->residual_violations,
        out->max_residual);
  }
  return out;
}

}  // namespace gtopt
