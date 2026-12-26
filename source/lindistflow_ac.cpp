/**
 * @file      lindistflow_ac.cpp
 * @brief     In-process AC check and sequential LP of the LinDistFlow
 *            model (see lindistflow_ac.hpp)
 * @date      2026-11-28
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <format>
#include <limits>
#include <map>
#include <numbers>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/builtin_defaults.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/capacitor_lp.hpp>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/lindistflow_ac.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/parallel_chunks.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

LdfAcConfig LdfAcConfig::from(const ModelOptions& mo)
{
  LdfAcConfig c;
  const auto mode = mo.ldf_ac_check.value_or(
      DefaultRef<std::string> {"model", "ldf-ac-check"});
  if (mode == "off") {
    c.mode = LdfAcMode::off;
  } else if (mode == "report") {
    c.mode = LdfAcMode::report;
  } else if (mode == "slp") {
    c.mode = LdfAcMode::slp;
  } else {
    throw std::invalid_argument(std::format(
        "ldf_ac_check must be off, report or slp (got '{}')", mode));
  }
  const auto method = mo.ldf_ac_method.value_or(
      DefaultRef<std::string> {"model", "ldf-ac-method"});
  if (method == "auto") {
    c.method = acpf::Method::automatic;
  } else if (method == "sweep") {
    c.method = acpf::Method::sweep;
  } else if (method == "newton") {
    c.method = acpf::Method::newton;
  } else {
    throw std::invalid_argument(std::format(
        "ldf_ac_method must be auto, sweep or newton (got '{}')", method));
  }
  const auto frac = mo.ldf_ac_fractional.value_or(
      DefaultRef<std::string> {"model", "ldf-ac-fractional"});
  if (frac != "scale" && frac != "skip") {
    throw std::invalid_argument(std::format(
        "ldf_ac_fractional must be scale or skip (got '{}')", frac));
  }
  c.scale_fractional = frac == "scale";
  c.pf_tolerance = mo.ldf_ac_tolerance.value_or(
      DefaultRef<double> {"model", "ldf-ac-tolerance"});
  c.max_iterations = mo.ldf_slp_iterations.value_or(
      DefaultRef<int> {"model", "ldf-slp-iterations"});
  c.tolerance = mo.ldf_slp_tolerance.value_or(
      DefaultRef<double> {"model", "ldf-slp-tolerance"});
  c.obj_tolerance = mo.ldf_slp_obj_tolerance.value_or(
      DefaultRef<double> {"model", "ldf-slp-obj-tolerance"});
  c.damping = mo.ldf_slp_damping.value_or(
      DefaultRef<double> {"model", "ldf-slp-damping"});
  c.trust_region = mo.ldf_slp_trust_region.value_or(
      DefaultRef<double> {"model", "ldf-slp-trust-region"});
  c.fix_integers = mo.ldf_slp_fix_integers.value_or(
      DefaultRef<bool> {"model", "ldf-slp-fix-integers"});
  c.calibrate =
      mo.ldf_calibrate.value_or(DefaultRef<bool> {"model", "ldf-calibrate"});
  const auto slack = mo.ldf_ac_slack.value_or(
      DefaultRef<std::string> {"model", "ldf-ac-slack"});
  if (slack == "single") {
    c.slack = LdfAcSlack::single;
  } else if (slack == "headroom") {
    c.slack = LdfAcSlack::headroom;
  } else if (slack == "pmax") {
    c.slack = LdfAcSlack::pmax;
  } else if (slack == "marginal") {
    c.slack = LdfAcSlack::marginal;
  } else {
    throw std::invalid_argument(std::format(
        "ldf_ac_slack must be single, headroom, pmax or marginal (got '{}')",
        slack));
  }
  c.threads =
      mo.ldf_ac_threads.value_or(DefaultRef<int> {"model", "ldf-ac-threads"});
  if (const auto lin = mo.ac_check_linear_solver.value_or(
          DefaultRef<std::string> {"model", "ac-check-linear-solver"});
      lin != "auto")
  {
    c.linear_auto = false;
    const auto parsed = sparse_lu::parse_backend(lin);
    if (!parsed) {
      throw std::invalid_argument(
          std::format("ac_check_linear_solver = {}: unknown backend (gtopt "
                      "--list-linear-solvers)",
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
    c.lu.pivot_mode = *mode;
  } else {
    throw std::invalid_argument(std::format(
        "ac_check_lu_pivot_mode must be relative or absolute (got '{}')", pm));
  }
  // a static-order failure re-pivots before the dense LU (after 1.4.0)
  c.lu.threshold_fallback = mo.ac_check_lu_threshold_fallback.value_or(
      DefaultRef<Bool> {"model", "ac-check-lu-threshold-fallback"});
  c.lu.growth_limit = mo.ac_check_lu_growth_limit.value_or(
      DefaultRef<double> {"model", "ac-check-lu-growth-limit"});
  if (!std::isfinite(c.lu.growth_limit)
      || (c.lu.growth_limit != 0.0 && c.lu.growth_limit < 1.0))
  {
    throw std::invalid_argument(
        std::format("ac_check_lu_growth_limit must be 0 (off) or a finite "
                    "value >= 1 (got {})",
                    c.lu.growth_limit));
  }
  c.block_stride = mo.ldf_ac_block_stride.value_or(
      DefaultRef<int> {"model", "ldf-ac-block-stride"});
  if (c.threads < 0 || c.block_stride < 1) {
    throw std::invalid_argument(
        "ldf_ac_threads must be >= 0 and ldf_ac_block_stride >= 1");
  }
  if (c.damping <= 0.0 || c.damping > 1.0 || std::isnan(c.damping)) {
    throw std::invalid_argument("ldf_slp_damping must be in (0, 1]");
  }
  if (!(c.pf_tolerance > 0.0) || c.max_iterations < 0 || c.tolerance < 0.0
      || c.trust_region < 0.0)
  {
    throw std::invalid_argument(
        "ldf_ac_tolerance must be > 0; ldf_slp_iterations, "
        "ldf_slp_tolerance and ldf_slp_trust_region >= 0");
  }
  return c;
}

namespace
{
// The helpers live in a named namespace inside the anonymous one:
// ac_check.cpp has its own AcChecker, BlockReport, CheckResult, Horizon,
// summarize, write_report, ... and a unity batch (GTOPT_UNITY_BUILD) may
// put both files in one translation unit.
namespace ldf
{

using Key = std::tuple<std::size_t, ScenarioUid, StageUid, BlockUid>;

/// The AC point of one line in one block.
struct LinePoint
{
  double isq {0.0};  ///< |I|² [p.u.]
  bool recv_b {true};  ///< power arrives at bus B
  double r {0.0};  ///< series r, x of the AC branch [p.u.]
  double x {0.0};
  double model_ploss {0.0};  ///< the LP's own booked loss (rows)
  double model_qloss {0.0};
  /// active draw of the reactive-loss secants at the sending end (part
  /// of model_ploss): the SLP moves it to the receiving end
  double draw_send {0.0};
  /// calibration sample: the LP's flow variables at the AC point and
  /// the AC drop w_a/t² − w_b
  double p_lp {0.0};
  double q_lp {0.0};
  double d_ac {0.0};
};

/// Calibrated drop row of one line in one stage:
/// w_a/t² − w_b = α·P + β·Q + c_b.
struct DropFit
{
  double alpha {0.0};
  double beta {0.0};
  std::map<BlockUid, double> c {};
};

/// Ridge least squares d ≈ αP + βQ + γ over the blocks, shrunk towards
/// the LinDistFlow prior (2r, 2x) (collinear P and Q of fixed power
/// factor loads leave the plain least squares singular); the per-block
/// residual becomes the block's constant, so the fit is exact at every
/// sample and only the sensitivities change.
[[nodiscard]] std::optional<DropFit> fit_drop(
    const std::vector<std::pair<BlockUid, const LinePoint*>>& pts)
{
  if (pts.size() < 3) {
    return std::nullopt;
  }
  const double r2 = 2.0 * pts.front().second->r;
  const double x2 = 2.0 * pts.front().second->x;
  double spp = 0.0;
  double sqq = 0.0;
  for (const auto& [b, p] : pts) {
    spp += p->p_lp * p->p_lp;
    sqq += p->q_lp * p->q_lp;
  }
  const double lam = (1e-6 * (spp + sqq)) + 1e-12;
  std::array<double, 9> a {};
  std::array<double, 3> rhs {lam * r2, lam * x2, 0.0};
  a[0] = lam;
  a[4] = lam;
  for (const auto& [b, p] : pts) {
    const std::array<double, 3> phi {p->p_lp, p->q_lp, 1.0};
    for (std::size_t i = 0; i < 3; ++i) {
      for (std::size_t j = 0; j < 3; ++j) {
        a[(i * 3) + j] += phi[i] * phi[j];
      }
      rhs[i] += phi[i] * p->d_ac;
    }
  }
  // Cramer's rule on the 3×3 normal equations
  const auto det3 = [](const std::array<double, 9>& m)
  {
    return (m[0] * ((m[4] * m[8]) - (m[5] * m[7])))
        - (m[1] * ((m[3] * m[8]) - (m[5] * m[6])))
        + (m[2] * ((m[3] * m[7]) - (m[4] * m[6])));
  };
  const double det = det3(a);
  if (!std::isfinite(det) || std::abs(det) < 1e-300) {
    return std::nullopt;
  }
  std::array<double, 3> sol {};
  for (std::size_t c = 0; c < 3; ++c) {
    auto m = a;
    for (std::size_t i = 0; i < 3; ++i) {
      m[(i * 3) + c] = rhs[i];
    }
    sol[c] = det3(m) / det;
  }
  DropFit f {.alpha = sol[0], .beta = sol[1]};
  if (!std::isfinite(f.alpha) || !std::isfinite(f.beta)) {
    return std::nullopt;
  }
  for (const auto& [b, p] : pts) {
    f.c[b] = p->d_ac - (f.alpha * p->p_lp) - (f.beta * p->q_lp);
  }
  return f;
}

/// The SLP state carried between iterations.
struct SlpState
{
  std::map<Key, double> isq;  ///< damped ℓ per (line, s, t, b)
  std::map<Key, double> cap_vsq;  ///< damped |V|² per (capacitor, s, t, b)
  std::map<Key, double> calib_c;  ///< damped calibrated drop constants
  std::map<RowIndex, std::pair<double, double>> row_base;
  std::map<ColIndex, std::pair<double, double>> col_base;
  std::map<RowIndex, double> row_shift;  ///< shift applied last time
  double trust {0.0};
};

/// Slack redistribution of one unit in one block.
struct UnitShare
{
  std::string unit;
  double mw {0.0};
  bool beyond {false};  ///< p + share outside [pmin, pmax]
};

/// The AC check of one (scenario, stage, block).
struct BlockReport
{
  ScenarioUid scenario {};
  StageUid stage {};
  BlockUid block {};
  bool converged {false};
  int iterations {0};
  acpf::Method method {acpf::Method::sweep};
  int loops {0};
  double seconds {0.0};
  double duration {1.0};  ///< block duration [h]
  double max_dv {0.0};  ///< max |V_AC − √w| [p.u.]
  std::string worst_bus {};
  double vmin {std::numeric_limits<double>::infinity()};
  double vmax {-std::numeric_limits<double>::infinity()};
  std::string vmin_bus {};
  std::string vmax_bus {};
  double loss_ac {0.0};  ///< Σ series losses [MW]
  double loss_ldf {0.0};  ///< the LP's line losses [MW]
  int overloads {0};  ///< lines above their MVA rating
  double max_loading {0.0};
  std::string overload_line {};
  double slack_mw {0.0};  ///< AC-minus-scheduled P taken by the slack
  double slack_mvar {0.0};
  double q_violation {0.0};  ///< slack Q beyond the units' range [MVAr]
  int beyond_limits {0};  ///< units pushed outside [pmin, pmax]
  std::vector<UnitShare> shares {};
};

/// One AC check over every (scenario, stage, block) of the system.
struct CheckResult
{
  double max_dv {0.0};
  double sum_dv {0.0};
  int n_dv {0};
  int blocks {0};
  int skipped {0};
  std::string worst {};
  std::map<Key, LinePoint> lines;
  std::map<Key, double> caps;  ///< |V_AC|² at the capacitor's bus
  std::map<std::tuple<ScenarioUid, StageUid, BlockUid>, double> block_dv;
  std::vector<BlockReport> reports;  ///< per checked block, in order
  /// LinDistFlow buses the AC power flow of a block did not reach from
  /// the slack (another radial island with its own reference bus, #910):
  /// the most of any block, and the first such bus / its block's slack.
  int unreached {0};
  std::string unreached_bus {};
  std::string unreached_slack {};
  std::string unreached_at {};
};

[[nodiscard]] bool finite_bound(double v, const LinearInterface& li) noexcept
{
  return std::abs(v) < std::min(li.infinity(), LinearProblem::DblMax / 2);
}

/// Index of a bus referenced by uid or name.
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

class AcChecker
{
public:
  AcChecker(SystemLP& system, const LdfAcConfig& cfg)
      : m_system_(system)
      , m_cfg_(cfg)
  {
  }

  /// AC power flow of every block at the current LP solution.
  CheckResult check(bool store_outputs)
  {
    const auto& li = m_system_.linear_interface();
    const auto view = li.get_col_sol();
    std::vector<double> sol(view.size());
    for (std::size_t i = 0; i < sol.size(); ++i) {
      sol[i] = view[ColIndex {static_cast<int>(i)}];
    }
    CheckResult res;
    for (const auto& scenario : m_system_.scene().scenarios()) {
      for (const auto& stage : m_system_.phase().stages()) {
        check_stage(scenario, stage, sol, res, store_outputs);
      }
    }
    return res;
  }

  /// Feed the AC terms of `pt` into the LP rows (see lindistflow_ac.hpp).
  /// A NaN / Inf term is an error and is not written: the caller stops
  /// the run, no re-solve.
  [[nodiscard]] std::optional<Error> apply(const CheckResult& pt, SlpState& st)
  {
    auto& li = m_system_.linear_interface();
    const double beta = m_cfg_.damping;
    std::map<RowIndex, double> shift;
    const auto& lines = m_system_.elements<LineLP>();
    // calibrated drop coefficients per (line, scenario, stage)
    std::map<std::tuple<std::size_t, ScenarioUid, StageUid>, DropFit> fits;
    if (m_cfg_.calibrate) {
      std::map<std::tuple<std::size_t, ScenarioUid, StageUid>,
               std::vector<std::pair<BlockUid, const LinePoint*>>>
          groups;
      for (const auto& [key, p] : pt.lines) {
        const auto& [li_idx, su, tu, bu] = key;
        if (p.r > 0.0 || p.x > 0.0) {
          groups[{li_idx, su, tu}].emplace_back(bu, &p);
        }
      }
      for (const auto& [g, pts] : groups) {
        if (auto f = fit_drop(pts)) {
          fits.emplace(g, std::move(*f));
        }
      }
    }
    for (const auto& [key, p] : pt.lines) {
      const auto& [li_idx, su, tu, bu] = key;
      auto [it, fresh] = st.isq.try_emplace(key, p.isq);
      if (!fresh) {
        it->second = (beta * p.isq) + ((1.0 - beta) * it->second);
      }
      const double ell = it->second;
      const auto& line = lines[li_idx];
      const auto* sc = find_scenario(su);
      const auto* sg = find_stage(tu);
      if (sc == nullptr || sg == nullptr) {
        continue;
      }
      const auto* rec = line.ldf_ac_rec(*sc, *sg, bu);
      if (rec == nullptr) {
        continue;
      }
      // voltage rows: −(±|z|²ℓ − the field offset already in the row),
      // or the calibrated coefficients and constant
      const double z2 = (p.r * p.r) + (p.x * p.x);
      double rhs = -(p.recv_b ? 1.0 : -1.0) * z2 * ell;
      const auto fit = fits.find({li_idx, su, tu});
      if (fit != fits.end()) {
        const double c = fit->second.c.at(bu);
        auto [cit, cfresh] = st.calib_c.try_emplace(key, c);
        if (!cfresh) {
          cit->second = (beta * c) + ((1.0 - beta) * cit->second);
        }
        rhs = cit->second;
        for (const double coef : {fit->second.alpha, fit->second.beta}) {
          if (auto err = detail::non_finite_slp_term(
                  "calibrated drop coefficient (line uid)",
                  static_cast<int>(line.uid()),
                  coef))
          {
            return err;
          }
        }
      }
      for (const auto row : line.ldf_ac_drop_rows(*sc, *sg, bu)) {
        shift[row] += rhs + rec->offset;
        if (fit == fits.end()) {
          continue;
        }
        for (const auto& [col, sign] : rec->drop_p) {
          if (li.get_coeff(row, col) != 0.0) {
            li.set_coeff(row, col, -fit->second.alpha * sign);
          }
        }
        if (rec->drop_q && li.get_coeff(row, *rec->drop_q) != 0.0) {
          li.set_coeff(row, *rec->drop_q, -fit->second.beta);
        }
      }
      // losses at the receiving end: AC minus what the rows already book
      const auto& bus_a = bus_rows(rec->bus_a, *sc, *sg, bu);
      const auto& bus_b = bus_rows(rec->bus_b, *sc, *sg, bu);
      const auto& recv = p.recv_b ? bus_b : bus_a;
      const auto& send = p.recv_b ? bus_a : bus_b;
      const double booked_p = rec->booked_pa + rec->booked_pb;
      const double booked_q = rec->booked_qa + rec->booked_qb;
      // The reactive-loss secants draw half their loss at the sending
      // end, outside the flow P of the drop row: give it back there and
      // book it at the receiving end with the rest, so that at the fixed
      // point the sending end injects P (= the AC sending power) and the
      // line's whole AC loss r·ℓ sits at the receiving end.
      double moved = 0.0;
      if (send.first && recv.first && p.draw_send != 0.0) {
        shift[*send.first] -= p.draw_send;
        moved = p.draw_send;
      }
      if (recv.first) {
        shift[*recv.first] += (p.r * ell) - p.model_ploss + moved - booked_p;
      }
      if (recv.second) {
        shift[*recv.second] += (p.x * ell) - p.model_qloss - booked_q;
      }
    }
    // rows: base + shift (rows shifted last time and not now go back)
    for (const auto& [row, old] : st.row_shift) {
      shift.try_emplace(row, 0.0);
    }
    for (const auto& [row, d] : shift) {
      if (auto err = detail::non_finite_slp_term(
              "row shift (LP row)", row.value_of(), d))
      {
        return err;
      }
    }
    for (const auto& [row, d] : shift) {
      auto [bit, fresh] = st.row_base.try_emplace(row);
      if (fresh) {
        bit->second = {li.get_row_low()[row], li.get_row_upp()[row]};
      }
      const auto [lo, up] = bit->second;
      // both bounds at once: moving one bound of an equality row past
      // the other one is refused by some backends
      li.set_row_bounds(row,
                        finite_bound(lo, li) ? lo + d : lo,
                        finite_bound(up, li) ? up + d : up);
    }
    st.row_shift = std::move(shift);

    // capacitors at the AC voltage
    const auto& caps = m_system_.elements<CapacitorLP>();
    for (const auto& [key, w] : pt.caps) {
      const auto& [ci, su, tu, bu] = key;
      auto [it, fresh] = st.cap_vsq.try_emplace(key, w);
      if (!fresh) {
        it->second = (beta * w) + ((1.0 - beta) * it->second);
      }
      const auto* sc = find_scenario(su);
      const auto* sg = find_stage(tu);
      if (sc == nullptr || sg == nullptr) {
        continue;
      }
      const auto& cap = caps[ci];
      const auto& n = cap.steps_cols_at(*sc, *sg);
      const auto nit = n.find(bu);
      const int b = cap_bus(ci);
      if (nit == n.end() || b < 0) {
        continue;
      }
      const auto& q =
          m_buses_[static_cast<std::size_t>(b)]->qbalance_rows_at(*sc, *sg);
      if (const auto qit = q.find(bu); qit != q.end()) {
        const double coef = cap.q_step_at(*sc, *sg) * it->second;
        if (auto err = detail::non_finite_slp_term(
                "capacitor coefficient (LP row)", qit->second.value_of(), coef))
        {
          return err;
        }
        li.set_coeff(qit->second, nit->second, coef);
      }
    }
    return std::nullopt;
  }

  /// Bound the bus w columns to ±trust around the current solution.
  void trust_region(SlpState& st, bool on)
  {
    auto& li = m_system_.linear_interface();
    const auto view = li.get_col_sol();
    for (const auto* bus : m_buses_) {
      for (const auto& scenario : m_system_.scene().scenarios()) {
        for (const auto& stage : m_system_.phase().stages()) {
          for (const auto& [bu, col] : bus->vsq_cols_at(scenario, stage)) {
            auto [it, fresh] = st.col_base.try_emplace(col);
            if (fresh) {
              it->second = {li.get_col_low()[col], li.get_col_upp()[col]};
            }
            const auto [lo, up] = it->second;
            if (!on || lo == up) {
              li.set_col_low(col, lo);
              li.set_col_upp(col, up);
              continue;
            }
            const double w = view[col];
            double nlo = std::max(lo, w - st.trust);
            double nup = std::min(up, w + st.trust);
            if (nlo > nup) {
              nlo = lo;
              nup = up;
            }
            li.set_col_low(col, nlo);
            li.set_col_upp(col, nup);
          }
        }
      }
    }
  }

  void index_buses()
  {
    const auto& buses = m_system_.elements<BusLP>();
    m_buses_.clear();
    for (const auto& bus : buses) {
      m_by_uid_[bus.uid()] = static_cast<int>(m_buses_.size());
      m_by_name_[bus.bus().name] = static_cast<int>(m_buses_.size());
      m_buses_.push_back(&bus);
    }
    m_gen_bus_.clear();
    for (const auto& g : m_system_.elements<GeneratorLP>()) {
      m_gen_bus_.push_back(bus_index(g.generator().bus, m_by_uid_, m_by_name_));
    }
    const auto& caps = m_system_.elements<CapacitorLP>();
    m_cap_bus_.clear();
    for (const auto& cap : caps) {
      m_cap_bus_.push_back(
          bus_index(cap.capacitor().bus, m_by_uid_, m_by_name_));
    }
  }

private:
  [[nodiscard]] int cap_bus(std::size_t ci) const { return m_cap_bus_[ci]; }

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

  /// (P balance row, Q balance row) of a bus in a block.
  [[nodiscard]] std::pair<std::optional<RowIndex>, std::optional<RowIndex>>
  bus_rows(Uid bus, const ScenarioLP& sc, const StageLP& sg, BlockUid bu) const
  {
    const auto it = m_by_uid_.find(bus);
    if (it == m_by_uid_.end()) {
      return {};
    }
    const auto* b = m_buses_[static_cast<std::size_t>(it->second)];
    std::pair<std::optional<RowIndex>, std::optional<RowIndex>> out;
    if (!b->vsq_cols_at(sc, sg).empty()) {
      const auto& p = b->balance_rows_at(sc, sg);
      if (const auto pit = p.find(bu); pit != p.end()) {
        out.first = pit->second;
      }
      const auto& q = b->qbalance_rows_at(sc, sg);
      if (const auto qit = q.find(bu); qit != q.end()) {
        out.second = qit->second;
      }
    }
    return out;
  }

  /// One block's AC network built from the LP solution.
  struct BlockCase
  {
    BlockUid bu {};
    double duration {1.0};
    bool ok {false};
    acpf::Network net {};
    std::vector<double> w;  ///< LP w per bus (−1: no LinDistFlow rows)
    std::vector<std::size_t> branch_line;  ///< line index per branch
    std::vector<std::pair<double, double>> model_loss;  ///< LP P/Q loss
    /// active draw of the reactive-loss secants at bus A / B (>= 0)
    std::vector<std::pair<double, double>> model_draw;
    std::vector<double> rating;  ///< MVA rating per branch (0: none)
    struct Unit
    {
      std::size_t gen {};
      int bus {-1};
      double p {0.0};
      double pmin {0.0};
      double pmax {0.0};
      double weight {0.0};  ///< distributed-slack weight
      double qmin {0.0};
      double qmax {0.0};
      double q {0.0};
      bool has_q {false};
    };
    std::vector<Unit> units;
  };

  /// Build the AC network of block `bu` (see the balance-row identity
  /// below); `ok` false when the block cannot be checked.
  BlockCase build_block(const ScenarioLP& scenario,
                        const StageLP& stage,
                        BlockUid bu,
                        const std::vector<double>& sol,
                        CheckResult& res)
  {
    const auto& li = m_system_.linear_interface();
    const auto& lines = m_system_.elements<LineLP>();
    const auto& caps = m_system_.elements<CapacitorLP>();
    const auto nb = m_buses_.size();
    const auto at = [&](ColIndex c)
    { return sol[static_cast<std::size_t>(c.value_of())]; };
    BlockCase bc;
    bc.bu = bu;
    auto& net = bc.net;
    net.s_load.assign(nb, acpf::Complex {});
    net.b_shunt.assign(nb, 0.0);
    net.slack = -1;
    bc.w.assign(nb, -1.0);
    auto& w = bc.w;
    bool any = false;
    for (std::size_t i = 0; i < nb; ++i) {
      const auto* bus = m_buses_[i];
      const auto& wc = bus->vsq_cols_at(scenario, stage);
      const auto it = wc.find(bu);
      if (it == wc.end()) {
        continue;
      }
      any = true;
      w[i] = at(it->second);
      const auto& b = bus->bus();
      const double sh = b.shunt_q.value_or(0.0);
      net.b_shunt[i] = sh;
      // the shunt's LP injection sh·w is not a load
      net.s_load[i] += acpf::Complex {0.0, sh * w[i]};
      if (net.slack < 0
          && (b.reference_voltage.has_value() || b.reference_theta.has_value()))
      {
        net.slack = static_cast<int>(i);
        net.v_slack = b.reference_voltage.value_or(1.0);
      }
    }
    if (!any) {
      return bc;
    }
    if (net.slack < 0) {
      ++res.skipped;
      warn_once("no reference bus (reference_voltage / reference_theta)");
      return bc;
    }
    // A balance row reads  Σ_other + Σ_line + shunt·w + cap = D + c,
    // c = the constants booked as line losses (fields + SLP shifts), so
    // the AC load of the bus is  −(Σ_other − D) = Σ_line + shunt·w +
    // cap − c  (rows at their bound: `allow_oversupply` spill counts as
    // curtailed generation).
    bool fractional = false;
    for (std::size_t k = 0; k < lines.size(); ++k) {
      const auto& line = lines[k];
      const auto* rec = line.ldf_ac_rec(scenario, stage, bu);
      if (rec == nullptr) {
        continue;
      }
      const auto ia = m_by_uid_.find(rec->bus_a);
      const auto ib = m_by_uid_.find(rec->bus_b);
      if (ia == m_by_uid_.end() || ib == m_by_uid_.end()) {
        continue;
      }
      const auto a = static_cast<std::size_t>(ia->second);
      const auto b = static_cast<std::size_t>(ib->second);
      double pa = 0.0;
      double pb = 0.0;
      for (const auto& [col, ca, cb] : rec->pterms) {
        pa += ca * at(col);
        pb += cb * at(col);
      }
      double qa = 0.0;
      double qb = 0.0;
      // The reactive flow column itself is lossless.  It is left out of
      // the LP's own reactive loss, because the DC end of a boundary
      // branch has no reactive balance: there qa + qb is the whole flow,
      // and the SLP would withdraw it once more at every iteration.
      double q_net = 0.0;
      for (const auto& [col, ca, cb] : rec->qterms) {
        qa += ca * at(col);
        qb += cb * at(col);
        if (col != rec->drop_q) {
          q_net += (ca + cb) * at(col);
        }
      }
      // the reactive-loss secants' active draw (`ldf_q_loss_segments`)
      // leaves the bus into the line, like a flow term
      double da = 0.0;
      double db = 0.0;
      for (const auto& [col, ca, cb] : rec->lossterms) {
        da += ca * at(col);
        db += cb * at(col);
      }
      net.s_load[a] += acpf::Complex {pa + da, qa};
      net.s_load[b] += acpf::Complex {pb + db, qb};
      // booked constants (ldf_* fields) are line losses, not bus loads
      net.s_load[a] -= acpf::Complex {rec->booked_pa, rec->booked_qa};
      net.s_load[b] -= acpf::Complex {rec->booked_pb, rec->booked_qb};
      // the LP's line-charging injection (b/2)·w is not a bus load
      if (rec->charging != 0.0) {
        const double wa_t =
            rec->ycol ? at(*rec->ycol) : w[a] / (rec->tap * rec->tap);
        net.s_load[a] += acpf::Complex {0.0, 0.5 * rec->charging * wa_t};
        net.s_load[b] += acpf::Complex {0.0, 0.5 * rec->charging * w[b]};
      }
      const double st = line.ldf_ac_status(scenario, stage, bu, sol);
      if (st < 1e-6) {
        continue;
      }
      double scale = 1.0;
      if (st < 1.0 - 1e-6) {
        fractional = true;
        scale = st;
      }
      double tap = rec->tap;
      if (rec->ycol) {
        const double y = at(*rec->ycol);
        if (y > 0.0 && w[a] > 0.0) {
          tap = std::sqrt(w[a] / y);
        }
      }
      net.branches.push_back({
          .from = static_cast<int>(a),
          .to = static_cast<int>(b),
          .r = rec->r_pu / scale,
          .x = rec->x_pu / scale,
          .tap = tap,
          .b = rec->charging * scale,
      });
      bc.branch_line.push_back(k);
      // the LP's own loss of the line (terms + booked constants + the
      // reactive-loss secants' draw)
      bc.model_loss.emplace_back(-(pa + pb + da + db), -q_net);
      bc.model_draw.emplace_back(-da, -db);
      double rating = line.param_tmax_ab(stage.uid(), bu).value_or(0.0);
      if (rec->cap_max > 0.0) {
        if (const auto c = line.capacity_col_at(stage)) {
          rating = at(*c);
        }
      }
      bc.rating.push_back(rating);
    }
    remove_slp_shifts(scenario, stage, bu, net);
    if (fractional && !m_cfg_.scale_fractional) {
      ++res.skipped;
      warn_once(
          "a fractionally built line: block not AC-checked "
          "(ldf_ac_fractional = skip)");
      return bc;
    }
    if (fractional) {
      warn_once(
          "fractionally built lines are AC-checked with their admittance "
          "scaled by the built fraction (ldf_ac_fractional = scale)");
    }
    // capacitors: the LP's q·κ·n is not a load; AC injects q·n·|V|²
    for (std::size_t ci = 0; ci < caps.size(); ++ci) {
      const int b = cap_bus(ci);
      if (b < 0) {
        continue;
      }
      const auto& cap = caps[ci];
      const auto& n = cap.steps_cols_at(scenario, stage);
      const auto nit = n.find(bu);
      if (nit == n.end()) {
        continue;
      }
      const auto& q = m_buses_[static_cast<std::size_t>(b)]->qbalance_rows_at(
          scenario, stage);
      const auto qit = q.find(bu);
      if (qit == q.end()) {
        continue;
      }
      const double steps = at(nit->second);
      const double coef = li.get_coeff(qit->second, nit->second);
      const auto bi = static_cast<std::size_t>(b);
      net.s_load[bi] += acpf::Complex {0.0, coef * steps};
      net.b_shunt[bi] += cap.q_step_at(scenario, stage) * steps;
    }
    // units: dispatch, limits and distributed-slack weights
    const auto& gens = m_system_.elements<GeneratorLP>();
    // an open bound is ±inf here, not the solver's infinity (1e20, 1e30)
    const auto unit_low = [&](ColIndex col)
    {
      return li.is_neg_inf(li.get_col_low_raw()[col])
          ? -std::numeric_limits<double>::infinity()
          : li.get_col_low()[col];
    };
    const auto unit_upp = [&](ColIndex col)
    {
      return li.is_pos_inf(li.get_col_upp_raw()[col])
          ? std::numeric_limits<double>::infinity()
          : li.get_col_upp()[col];
    };
    for (std::size_t g = 0; g < gens.size(); ++g) {
      const int bi = m_gen_bus_[g];
      if (bi < 0 || w[static_cast<std::size_t>(bi)] < 0.0) {
        continue;
      }
      const auto& pc = gens[g].lookup_generation_cols(scenario, stage);
      const auto pit = pc.find(bu);
      if (pit == pc.end()) {
        continue;
      }
      BlockCase::Unit u {
          .gen = g,
          .bus = bi,
          .p = at(pit->second),
          .pmin = unit_low(pit->second),
          .pmax = unit_upp(pit->second),
      };
      const auto& qc = gens[g].qgen_cols_at(scenario, stage);
      if (const auto qit = qc.find(bu); qit != qc.end()) {
        u.has_q = true;
        u.q = at(qit->second);
        u.qmin = unit_low(qit->second);
        u.qmax = unit_upp(qit->second);
      }
      const double head = std::max(u.pmax - u.p, 0.0);
      switch (m_cfg_.slack) {
        case LdfAcSlack::headroom:
          u.weight = std::isfinite(head) ? head : 0.0;
          break;
        case LdfAcSlack::pmax:
          u.weight = std::isfinite(u.pmax) ? std::max(u.pmax, 0.0) : 0.0;
          break;
        case LdfAcSlack::marginal:
          // basic (marginal) units: strictly inside their bounds
          u.weight = (u.p > u.pmin + 1e-6 && u.p < u.pmax - 1e-6
                      && std::isfinite(head))
              ? head
              : 0.0;
          break;
        case LdfAcSlack::single:
          break;
      }
      bc.units.push_back(u);
    }
    if (m_cfg_.slack != LdfAcSlack::single) {
      net.participation.assign(nb, 0.0);
      for (const auto& u : bc.units) {
        net.participation[static_cast<std::size_t>(u.bus)] += u.weight;
      }
      if (!net.distributed()) {
        warn_once(
            "distributed slack: no unit has a participation weight in a "
            "block; that block uses the single slack");
        net.participation.clear();
      }
    }
    bc.ok = true;
    return bc;
  }

  /// AC power flow of every (sampled) block of a stage: the networks are
  /// built in block order, solved in parallel over contiguous chunks
  /// with one `acpf::Workspace` per chunk (tree, Newton structure and LU
  /// reused, no allocation after the first block) and each block warm started
  /// from the previous one of its chunk, then reported in block order.
  void check_stage(const ScenarioLP& scenario,
                   const StageLP& stage,
                   const std::vector<double>& sol,
                   CheckResult& res,
                   bool store)
  {
    const auto& lines = m_system_.elements<LineLP>();
    const auto& caps = m_system_.elements<CapacitorLP>();
    const auto& gens = m_system_.elements<GeneratorLP>();
    const auto nb = m_buses_.size();
    std::vector<BlockCase> cases;
    const auto& blocks = stage.blocks();
    for (std::size_t q = 0; q < blocks.size(); ++q) {
      if (q % static_cast<std::size_t>(m_cfg_.block_stride) != 0) {
        continue;
      }
      auto bc = build_block(scenario, stage, blocks[q].uid(), sol, res);
      bc.duration = blocks[q].duration();
      if (bc.ok) {
        cases.push_back(std::move(bc));
      }
    }
    if (cases.empty()) {
      return;
    }
    std::vector<acpf::Result> results(cases.size());
    std::vector<double> secs(cases.size(), 0.0);
    const auto hw = static_cast<std::size_t>(
        std::max(1U, std::thread::hardware_concurrency()));
    const auto nthreads = std::min(
        cases.size(),
        m_cfg_.threads > 0 ? static_cast<std::size_t>(m_cfg_.threads) : hw);
    const auto backend = m_cfg_.linear_auto
        ? sparse_lu::choose_auto(2 * static_cast<int>(nb),
                                 static_cast<int>(nthreads))
        : m_cfg_.linear_solver;
    sparse_lu::SymbolicCache symbolics;  // shared by the chunks
    const auto run_chunk = [&](std::size_t lo, std::size_t hi)
    {
      std::vector<acpf::Complex> prev;
      // this chunk's power-flow workspace: tree, admittance structure,
      // Newton order and LU cache reused block to block, no heap
      // allocation after the first block
      acpf::Workspace pf {backend};
      pf.newton().lu_options = m_cfg_.lu;
      pf.newton().symbolic_cache = &symbolics;
      for (std::size_t c = lo; c < hi; ++c) {
        const auto t0 = std::chrono::steady_clock::now();
        results[c] = pf.solve(cases[c].net,
                              {
                                  .method = m_cfg_.method,
                                  .tolerance = m_cfg_.pf_tolerance,
                                  .v_start = prev,
                              });
        secs[c] =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
                .count();
        if (results[c].converged) {
          prev = results[c].v;
        }
      }
    };
    // An exception in a chunk (allocation, sparse-LU workspace) is
    // rethrown here after every thread joined, and `ldf_ac_refine` turns
    // it into an `Error` (never `std::terminate`).
    run_chunked(cases.size(), nthreads, run_chunk);

    for (std::size_t c = 0; c < cases.size(); ++c) {
      const auto& bc = cases[c];
      const auto& r = results[c];
      const auto bu = bc.bu;
      const auto& net = bc.net;
      const auto& w = bc.w;
      BlockReport rep {
          .scenario = scenario.uid(),
          .stage = stage.uid(),
          .block = bu,
          .converged = r.converged,
          .iterations = r.iterations,
          .method = r.used,
          .loops = r.loops,
          .seconds = secs[c],
          .duration = bc.duration,
      };
      if (!r.converged) {
        ++res.skipped;
        warn_once(std::format("AC power flow did not converge: {}", r.message));
        res.reports.push_back(std::move(rep));
        continue;
      }
      if (!r.message.empty()) {
        warn_once(r.message);
      }
      if (r.loops > 0) {
        info_once(std::format("meshed network: {} loop(s), solved by {}",
                              r.loops,
                              r.used == acpf::Method::newton
                                  ? "Newton-Raphson"
                                  : "loop compensation"));
      }
      ++res.blocks;
      // LinDistFlow buses off the slack's island (NaN voltage, #910): the
      // AC check covers only the slack's island, and the SLP cannot
      // linearise the others (`run_ldf_ac` refuses `slp` then).
      int unreached = 0;
      for (std::size_t i = 0; i < nb; ++i) {
        if (w[i] < 0.0 || !std::isnan(r.v[i].real())) {
          continue;
        }
        if (unreached == 0 && res.unreached_bus.empty()) {
          res.unreached_bus = m_buses_[i]->bus().name;
          res.unreached_slack =
              m_buses_[static_cast<std::size_t>(net.slack)]->bus().name;
          res.unreached_at = std::format(
              "scenario {} stage {} block {}", scenario.uid(), stage.uid(), bu);
        }
        ++unreached;
      }
      res.unreached = std::max(res.unreached, unreached);
      double bmax = 0.0;
      for (std::size_t i = 0; i < nb; ++i) {
        if (w[i] < 0.0 || std::isnan(r.v[i].real())) {
          continue;
        }
        const double vac = std::abs(r.v[i]);
        const double dv = std::abs(vac - std::sqrt(std::max(w[i], 0.0)));
        res.sum_dv += dv;
        ++res.n_dv;
        if (dv > bmax) {
          bmax = dv;
          rep.worst_bus = m_buses_[i]->bus().name;
        }
        if (dv > res.max_dv) {
          res.max_dv = dv;
          res.worst =
              std::format("bus '{}' block {}", m_buses_[i]->bus().name, bu);
        }
        if (vac < rep.vmin) {
          rep.vmin = vac;
          rep.vmin_bus = m_buses_[i]->bus().name;
        }
        if (vac > rep.vmax) {
          rep.vmax = vac;
          rep.vmax_bus = m_buses_[i]->bus().name;
        }
        if (store) {
          m_buses_[i]->set_ac_voltage(scenario, stage, bu, vac);
        }
      }
      rep.max_dv = bmax;
      res.block_dv[{scenario.uid(), stage.uid(), bu}] = bmax;
      for (std::size_t k = 0; k < bc.branch_line.size(); ++k) {
        const auto& br = net.branches[k];
        const double isq = r.isq(static_cast<int>(k));
        const auto li_idx = bc.branch_line[k];
        rep.loss_ac += r.loss[k].real();
        rep.loss_ldf += bc.model_loss[k].first;
        const double s_to = std::abs(r.s_from[k] - r.loss[k]);
        const double smax = std::max(std::abs(r.s_from[k]), s_to);
        if (bc.rating[k] > 0.0 && smax > bc.rating[k] * (1.0 + 1e-6)) {
          ++rep.overloads;
          rep.max_loading = std::max(rep.max_loading, smax / bc.rating[k]);
          if (rep.overload_line.empty()
              || smax / bc.rating[k] >= rep.max_loading)
          {
            rep.overload_line = lines[li_idx].line().name;
          }
        }
        res.lines[{li_idx, scenario.uid(), stage.uid(), bu}] = LinePoint {
            .isq = isq,
            .recv_b = r.s_from[k].real() >= 0.0,
            .r = br.r,
            .x = br.x,
            .model_ploss = bc.model_loss[k].first,
            .model_qloss = bc.model_loss[k].second,
            .draw_send = r.s_from[k].real() >= 0.0 ? bc.model_draw[k].first
                                                   : bc.model_draw[k].second,
            .p_lp = r.s_from[k].real()
                - (r.s_from[k].real() >= 0.0 ? 0.0 : br.r * isq),
            .q_lp = r.s_from[k].imag()
                - (r.s_from[k].real() >= 0.0 ? 0.0 : br.x * isq),
            .d_ac = (std::norm(r.v[static_cast<std::size_t>(br.from)])
                     / (br.tap * br.tap))
                - std::norm(r.v[static_cast<std::size_t>(br.to)]),
        };
        if (store) {
          const auto& line = lines[li_idx];
          const double vkv =
              m_buses_[static_cast<std::size_t>(br.to)]->voltage();
          const double ika =
              std::sqrt(isq) / (std::numbers::sqrt3 * (vkv > 0.0 ? vkv : 1.0));
          line.set_ac_result(scenario, stage, bu, ika, br.r * isq);
        }
      }
      // slack redistribution: the AC-minus-scheduled mismatch per unit
      const auto sl = static_cast<std::size_t>(net.slack);
      const bool dist = !net.participation.empty();
      const double mismatch =
          dist ? r.slack_p : r.s_bus[sl].real() + net.s_load[sl].real();
      rep.slack_mw = mismatch;
      double wsum = 0.0;
      for (const auto& u : bc.units) {
        if (dist) {
          wsum += u.weight;
        } else if (u.bus == net.slack) {
          wsum +=
              std::isfinite(u.pmax - u.p) ? std::max(u.pmax - u.p, 1e-9) : 1.0;
        }
      }
      double qmin = 0.0;
      double qmax = 0.0;
      double q_lp_slack = 0.0;
      bool slack_q = false;
      for (const auto& u : bc.units) {
        double wgt = 0.0;
        if (dist) {
          wgt = u.weight;
        } else if (u.bus == net.slack) {
          wgt =
              std::isfinite(u.pmax - u.p) ? std::max(u.pmax - u.p, 1e-9) : 1.0;
        }
        if (u.bus == net.slack && u.has_q) {
          slack_q = true;
          qmin += u.qmin;
          qmax += u.qmax;
          q_lp_slack += u.q;
        }
        if (wgt <= 0.0 || wsum <= 0.0) {
          continue;
        }
        const double share = mismatch * wgt / wsum;
        const double p = u.p + share;
        const bool beyond = p > u.pmax + 1e-6 || p < u.pmin - 1e-6;
        rep.shares.push_back({
            .unit = gens[u.gen].generator().name,
            .mw = share,
            .beyond = beyond,
        });
        rep.beyond_limits += beyond ? 1 : 0;
      }
      // Q at the slack bus: AC need vs the units' reactive range there
      // Q at the slack bus: the units' LP Q plus the AC-minus-LP
      // mismatch (−s_load is the LP's gen − load of the bus), against
      // their reactive range
      if (slack_q) {
        const double q_units =
            q_lp_slack + r.s_bus[sl].imag() + net.s_load[sl].imag();
        rep.slack_mvar = q_units - q_lp_slack;
        if (q_units > qmax + 1e-6) {
          rep.q_violation = q_units - qmax;
        } else if (q_units < qmin - 1e-6) {
          rep.q_violation = q_units - qmin;
        }
      }
      for (std::size_t ci = 0; ci < caps.size(); ++ci) {
        const int b = cap_bus(ci);
        if (b >= 0 && !std::isnan(r.v[static_cast<std::size_t>(b)].real())) {
          res.caps[{ci, scenario.uid(), stage.uid(), bu}] =
              std::norm(r.v[static_cast<std::size_t>(b)]);
        }
      }
      res.reports.push_back(std::move(rep));
    }
  }

  /// The SLP's own row shifts at the receiving buses are line losses,
  /// not bus loads: take them out of the bus loads of the AC network.
  void remove_slp_shifts(const ScenarioLP& sc,
                         const StageLP& sg,
                         BlockUid bu,
                         acpf::Network& net) const
  {
    if (m_state_ == nullptr) {
      return;
    }
    for (std::size_t i = 0; i < m_buses_.size(); ++i) {
      const auto rows = bus_rows(m_buses_[i]->uid(), sc, sg, bu);
      double dp = 0.0;
      double dq = 0.0;
      if (rows.first) {
        if (const auto it = m_state_->row_shift.find(*rows.first);
            it != m_state_->row_shift.end())
        {
          dp = it->second;
        }
      }
      if (rows.second) {
        if (const auto it = m_state_->row_shift.find(*rows.second);
            it != m_state_->row_shift.end())
        {
          dq = it->second;
        }
      }
      net.s_load[i] -= acpf::Complex {dp, dq};
    }
  }

  void warn_once(const std::string& msg)
  {
    if (m_warned_.insert(msg).second) {
      SPDLOG_WARN("LinDistFlow AC check: {}", msg);
    }
  }
  void info_once(const std::string& msg)
  {
    if (m_warned_.insert(msg).second) {
      SPDLOG_INFO("LinDistFlow AC check: {}", msg);
    }
  }

public:
  void set_state(const SlpState* st) noexcept { m_state_ = st; }

private:
  // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members)
  // a short-lived helper of `ldf_ac_refine`, never outlives either
  SystemLP& m_system_;
  const LdfAcConfig& m_cfg_;
  // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)
  std::vector<const BusLP*> m_buses_;
  std::map<Uid, int> m_by_uid_;
  std::map<std::string, int> m_by_name_;
  std::vector<int> m_cap_bus_;
  std::vector<int> m_gen_bus_;
  std::set<std::string> m_warned_;
  const SlpState* m_state_ {nullptr};
};

/// Horizon summary of the per-block reports.
struct Horizon
{
  int total {0};
  int converged {0};
  double vmin {std::numeric_limits<double>::infinity()};
  double vmax {-std::numeric_limits<double>::infinity()};
  std::string vmin_at {};
  std::string vmax_at {};
  int overload_blocks {0};
  int q_violation_blocks {0};
  int beyond_limit_blocks {0};
  double loss_ac_mwh {0.0};
  double loss_ldf_mwh {0.0};
  double seconds {0.0};
  double max_seconds {0.0};
  std::vector<const BlockReport*> worst;  ///< by max |ΔV|, at most 5
};

[[nodiscard]] Horizon summarize(const CheckResult& c)
{
  Horizon h;
  std::vector<const BlockReport*> conv;
  for (const auto& r : c.reports) {
    ++h.total;
    h.seconds += r.seconds;
    h.max_seconds = std::max(h.max_seconds, r.seconds);
    if (!r.converged) {
      continue;
    }
    ++h.converged;
    conv.push_back(&r);
    const auto where = [&](const std::string& bus)
    {
      return std::format("{} s{} t{} b{}", bus, r.scenario, r.stage, r.block);
    };
    if (r.vmin < h.vmin) {
      h.vmin = r.vmin;
      h.vmin_at = where(r.vmin_bus);
    }
    if (r.vmax > h.vmax) {
      h.vmax = r.vmax;
      h.vmax_at = where(r.vmax_bus);
    }
    h.overload_blocks += r.overloads > 0 ? 1 : 0;
    h.q_violation_blocks += r.q_violation != 0.0 ? 1 : 0;
    h.beyond_limit_blocks += r.beyond_limits > 0 ? 1 : 0;
    h.loss_ac_mwh += r.loss_ac * r.duration;
    h.loss_ldf_mwh += r.loss_ldf * r.duration;
  }
  std::ranges::sort(conv,
                    [](const BlockReport* a, const BlockReport* b)
                    { return a->max_dv > b->max_dv; });
  conv.resize(std::min<std::size_t>(conv.size(), 5));
  h.worst = std::move(conv);
  return h;
}

[[nodiscard]] std::string_view method_name(acpf::Method m) noexcept
{
  switch (m) {
    case acpf::Method::newton:
      return "newton";
    case acpf::Method::sweep:
      return "sweep";
    case acpf::Method::automatic:
      break;
  }
  return "auto";
}

void write_report(
    const SystemLP& system,
    const std::vector<std::tuple<int, double, double, double>>& its,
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
      SPDLOG_WARN("LinDistFlow AC check: {}", written.error());
    }
  };
  const auto num = [](const auto& v) { return std::format("{}", v); };
  const auto f6 = [](double v) { return std::format("{:.6f}", v); };
  const auto e6 = [](double v) { return std::format("{:.6e}", v); };
  {
    CsvTable iterations {{
        {.name = "iteration", .kind = CsvKind::number},
        {.name = "obj_value", .kind = CsvKind::number},
        {.name = "max_dv", .kind = CsvKind::number},
        {.name = "mean_dv", .kind = CsvKind::number},
    }};
    for (const auto& [k, obj, mx, mean] : its) {
      iterations.add_row({
          num(k),
          // Confidential market mode: the objective holds the offer-cost
          // term (solution.csv leaves it empty too).
          confidential_mode_active() ? std::string {}
                                     : std::format("{:.10g}", obj),
          e6(mx),
          e6(mean),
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
        {.name = "q_violation_blocks", .kind = CsvKind::number},
        {.name = "beyond_limit_blocks", .kind = CsvKind::number},
        {.name = "loss_ac_mwh", .kind = CsvKind::number},
        {.name = "loss_ldf_mwh", .kind = CsvKind::number},
        {.name = "seconds", .kind = CsvKind::number},
        {.name = "max_block_seconds", .kind = CsvKind::number},
    }};
    summary.add_row({
        num(h.total),
        num(h.converged),
        f6(h.vmin),
        num(h.vmin_at),
        f6(h.vmax),
        num(h.vmax_at),
        num(h.overload_blocks),
        num(h.q_violation_blocks),
        num(h.beyond_limit_blocks),
        f6(h.loss_ac_mwh),
        f6(h.loss_ldf_mwh),
        std::format("{:.4f}", h.seconds),
        f6(h.max_seconds),
    });
    // two tables in one file, an empty line between them
    const auto path = dir / std::format("ac_check_{}.csv", tag);
    if (auto written = write_csv_sections(path, {&iterations, &summary});
        !written)
    {
      SPDLOG_WARN("LinDistFlow AC check: {}", written.error());
    }
  }
  {
    CsvTable blocks {{
        {.name = "scenario", .kind = CsvKind::number},
        {.name = "stage", .kind = CsvKind::number},
        {.name = "block", .kind = CsvKind::number},
        {.name = "converged", .kind = CsvKind::number},
        {.name = "method", .kind = CsvKind::text},
        {.name = "iterations", .kind = CsvKind::number},
        {.name = "loops", .kind = CsvKind::number},
        {.name = "max_dv", .kind = CsvKind::number},
        {.name = "worst_bus", .kind = CsvKind::text},
        {.name = "vmin", .kind = CsvKind::number},
        {.name = "vmin_bus", .kind = CsvKind::text},
        {.name = "vmax", .kind = CsvKind::number},
        {.name = "vmax_bus", .kind = CsvKind::text},
        {.name = "loss_ac_mw", .kind = CsvKind::number},
        {.name = "loss_ldf_mw", .kind = CsvKind::number},
        {.name = "overloads", .kind = CsvKind::number},
        {.name = "max_loading", .kind = CsvKind::number},
        {.name = "overload_line", .kind = CsvKind::text},
        {.name = "slack_mw", .kind = CsvKind::number},
        {.name = "slack_mvar", .kind = CsvKind::number},
        {.name = "q_violation_mvar", .kind = CsvKind::number},
        {.name = "units_beyond_limits", .kind = CsvKind::number},
        {.name = "seconds", .kind = CsvKind::number},
    }};
    for (const auto& r : last.reports) {
      blocks.add_row({
          num(r.scenario),
          num(r.stage),
          num(r.block),
          r.converged ? "1" : "0",
          num(method_name(r.method)),
          num(r.iterations),
          num(r.loops),
          e6(r.max_dv),
          num(r.worst_bus),
          f6(r.converged ? r.vmin : 0.0),
          num(r.vmin_bus),
          f6(r.converged ? r.vmax : 0.0),
          num(r.vmax_bus),
          f6(r.loss_ac),
          f6(r.loss_ldf),
          num(r.overloads),
          std::format("{:.4f}", r.max_loading),
          num(r.overload_line),
          f6(r.slack_mw),
          f6(r.slack_mvar),
          f6(r.q_violation),
          num(r.beyond_limits),
          f6(r.seconds),
      });
    }
    save("ac_check_blocks", blocks);
  }
  bool any_share = false;
  for (const auto& r : last.reports) {
    any_share = any_share || !r.shares.empty();
  }
  if (any_share) {
    CsvTable slack {{
        {.name = "scenario", .kind = CsvKind::number},
        {.name = "stage", .kind = CsvKind::number},
        {.name = "block", .kind = CsvKind::number},
        {.name = "unit", .kind = CsvKind::text},
        {.name = "mw", .kind = CsvKind::number},
        {.name = "beyond_limits", .kind = CsvKind::number},
    }};
    for (const auto& r : last.reports) {
      for (const auto& u : r.shares) {
        slack.add_row({
            num(r.scenario),
            num(r.stage),
            num(r.block),
            num(u.unit),
            f6(u.mw),
            u.beyond ? "1" : "0",
        });
      }
    }
    save("ac_check_slack", slack);
  }
}

/// The check / SLP loop of `ldf_ac_refine` (mode != off).
std::expected<LdfAcStats, Error> run_ldf_ac(SystemLP& system,
                                            const SolverOptions& solver_options,
                                            const LdfAcConfig& cfg)
{
  LdfAcStats stats;
  system.rebuild_collections_if_needed();
  AcChecker checker(system, cfg);
  checker.index_buses();
  auto& li = system.linear_interface();
  const auto t0 = std::chrono::steady_clock::now();

  std::vector<std::tuple<int, double, double, double>> history;
  const auto mean_of = [](const CheckResult& c)
  { return c.n_dv > 0 ? c.sum_dv / c.n_dv : 0.0; };

  SlpState state;
  state.trust = cfg.trust_region;
  checker.set_state(&state);
  auto pt = checker.check(cfg.mode == LdfAcMode::report);
  double obj = li.get_obj_value();
  history.emplace_back(0, obj, pt.max_dv, mean_of(pt));

  // Several radial islands, each with its own reference bus (#910): one
  // AC power flow from one slack reaches one island only.  The SLP would
  // feed the NaN AC terms of the other islands into the LP rows (an
  // "LP_VALIDATION NaN rhs" re-solve that still exited 0), so it is
  // refused with a clear error; `report` checks the slack's island and
  // says so.
  const auto unreached_message = [&](const CheckResult& c)
  {
    return std::format(
        "{} LinDistFlow bus(es) are not connected to the AC slack bus '{}' "
        "(first: bus '{}' at {}); the AC check covers the slack's island "
        "only (several radial islands, each with its own reference bus, "
        "are not supported yet: #910)",
        c.unreached,
        c.unreached_slack,
        c.unreached_bus,
        c.unreached_at);
  };
  const auto refuse_unreached =
      [&](const CheckResult& c) -> std::optional<Error>
  {
    if (cfg.mode != LdfAcMode::slp || c.unreached == 0) {
      return std::nullopt;
    }
    return Error {
        .code = ErrorCode::InvalidInput,
        .message = std::format(
            "ldf_ac_check = slp: {}; split the case into one case per island "
            "or use ldf_ac_check = report",
            unreached_message(c)),
    };
  };
  if (auto err = refuse_unreached(pt)) {
    return std::unexpected(std::move(*err));
  }
  if (pt.unreached > 0) {
    SPDLOG_WARN("LinDistFlow AC check: {}", unreached_message(pt));
  }

  if (cfg.mode == LdfAcMode::slp) {
    if (cfg.fix_integers) {
      const auto view = li.get_col_sol();
      const auto ncols = li.get_numcols();
      for (Index c = 0; c < ncols; ++c) {
        const ColIndex col {static_cast<int>(c)};
        if (li.is_integer(col)) {
          const double v = std::round(view[col]);
          li.set_col_low(col, v);
          li.set_col_upp(col, v);
          li.set_continuous(col);
          ++stats.fixed_integers;
        }
      }
    }
    // `ldf_slp_fix_integers = false`: every iteration is a MIP.  The
    // polish of the previous MIP left its plan fixed (`unfix_mip`):
    // release it, with that plan as the MIP start.
    const auto resolve_iteration = [&]
    {
      if (!cfg.fix_integers && li.mip_fixed()) {
        const auto x0 = li.get_col_sol_raw();
        const std::vector<double> x(x0.begin(), x0.end());
        std::ignore = li.unfix_mip();
        std::ignore = li.set_mip_start(x, MipStartEffort::repair);
      }
      return system.resolve(solver_options);
    };
    double best = pt.max_dv;
    stats.converged = pt.max_dv < cfg.tolerance;
    for (int it = 1; it <= cfg.max_iterations && !stats.converged; ++it) {
      if (auto err = checker.apply(pt, state)) {
        err->message =
            std::format("LinDistFlow SLP iteration {}: {}", it, err->message);
        return std::unexpected(std::move(*err));
      }
      const bool tr = cfg.trust_region > 0.0;
      if (tr) {
        checker.trust_region(state, /*on=*/true);
      }
      auto result = resolve_iteration();
      if (tr && (!result || *result != 0)) {
        SPDLOG_WARN(
            "LinDistFlow SLP iteration {}: infeasible inside the trust "
            "region, re-solving without it",
            it);
        checker.trust_region(state, /*on=*/false);
        result = resolve_iteration();
      }
      if (!result) {
        return std::unexpected(std::move(result.error()));
      }
      if (*result != 0) {
        return std::unexpected(Error {
            .code = ErrorCode::SolverError,
            .message = std::format(
                "LinDistFlow SLP iteration {}: LP not optimal (status {})",
                it,
                *result),
        });
      }
      stats.iterations = it;
      const double new_obj = li.get_obj_value();
      pt = checker.check(/*store_outputs=*/false);
      // a re-solve can open a switch and split an island off the slack
      if (auto err = refuse_unreached(pt)) {
        return std::unexpected(std::move(*err));
      }
      history.emplace_back(it, new_obj, pt.max_dv, mean_of(pt));
      SPDLOG_INFO(
          "LinDistFlow SLP iteration {}: obj {}, max |V_LDF - V_AC| "
          "{:.3e} p.u. ({}), mean {:.3e}",
          it,
          confidential_value(new_obj, 8),
          pt.max_dv,
          pt.worst,
          mean_of(pt));
      const bool obj_ok = std::abs(new_obj - obj)
          <= cfg.obj_tolerance * std::max(1.0, std::abs(new_obj));
      obj = new_obj;
      stats.converged = pt.max_dv < cfg.tolerance && obj_ok;
      if (tr && pt.max_dv >= best) {
        state.trust *= 0.5;
      }
      best = std::min(best, pt.max_dv);
    }
    // outputs of the final point
    pt = checker.check(/*store_outputs=*/true);
  } else {
    stats.converged = true;
  }
  stats.max_dv = pt.max_dv;
  stats.mean_dv = mean_of(pt);
  stats.blocks = pt.blocks;
  stats.skipped = pt.skipped;
  stats.unreached_buses = pt.unreached;
  const auto horizon = summarize(pt);
  write_report(system, history, pt, horizon);
  const double secs =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
          .count();
  SPDLOG_INFO(
      "LinDistFlow AC check ({}): {} block(s), max |V_LDF - V_AC| {:.3e} "
      "p.u. at {}, mean {:.3e}; {} re-solve(s){}; {:.2f} s",
      cfg.mode == LdfAcMode::slp ? "slp" : "report",
      pt.blocks,
      pt.max_dv,
      pt.worst.empty() ? "-" : pt.worst,
      stats.mean_dv,
      stats.iterations,
      cfg.mode == LdfAcMode::slp
          ? (stats.converged ? ", converged" : ", NOT converged")
          : "",
      secs);
  SPDLOG_INFO(
      "LinDistFlow AC check horizon: {}/{} block(s) converged, V {}; {} "
      "block(s) with MVA overloads, {} with slack Q "
      "beyond its range, {} with units pushed beyond pmin/pmax; losses AC "
      "{:.4f} MWh vs LinDistFlow {:.4f} MWh; {:.2f} ms/block (max {:.2f})",
      horizon.converged,
      horizon.total,
      horizon.converged > 0 ? std::format("{:.4f} ({}) to {:.4f} ({})",
                                          horizon.vmin,
                                          horizon.vmin_at,
                                          horizon.vmax,
                                          horizon.vmax_at)
                            : std::string {"-"},
      horizon.overload_blocks,
      horizon.q_violation_blocks,
      horizon.beyond_limit_blocks,
      horizon.loss_ac_mwh,
      horizon.loss_ldf_mwh,
      horizon.total > 0 ? 1e3 * horizon.seconds / horizon.total : 0.0,
      1e3 * horizon.max_seconds);
  for (const auto* w : horizon.worst) {
    SPDLOG_INFO("  worst block s{} t{} b{}: max |dV| {:.3e} at '{}'",
                w->scenario,
                w->stage,
                w->block,
                w->max_dv,
                w->worst_bus);
  }
  if (pt.skipped > 0) {
    SPDLOG_WARN("LinDistFlow AC check: {} block(s) not checked", pt.skipped);
  }
  stats.horizon_blocks = horizon.total;
  stats.converged_blocks = horizon.converged;
  stats.overload_blocks = horizon.overload_blocks;
  stats.q_violation_blocks = horizon.q_violation_blocks;
  stats.beyond_limit_blocks = horizon.beyond_limit_blocks;
  stats.loss_ac_mwh = horizon.loss_ac_mwh;
  stats.loss_ldf_mwh = horizon.loss_ldf_mwh;
  return stats;
}

}  // namespace ldf
}  // namespace

std::optional<Error> detail::non_finite_slp_term(std::string_view what,
                                                 int row,
                                                 double value)
{
  if (std::isfinite(value)) {
    return std::nullopt;
  }
  return Error {
      .code = ErrorCode::SolverError,
      .message =
          std::format("non-finite {} {}: {}; the AC power flow gave no usable "
                      "point there, the LP is not re-solved",
                      what,
                      row,
                      value),
  };
}

std::expected<LdfAcStats, Error> ldf_ac_refine(
    SystemLP& system, const SolverOptions& solver_options)
{
  const auto& opts = system.options();
  if (!opts.use_lindistflow()) {
    return LdfAcStats {};
  }
  LdfAcConfig cfg;
  try {
    cfg = LdfAcConfig::from(opts.model_options());
  } catch (const std::invalid_argument& e) {
    return std::unexpected(Error {
        .code = ErrorCode::InvalidInput,
        .message = e.what(),
    });
  }
  if (cfg.mode == LdfAcMode::off) {
    return LdfAcStats {};
  }
  // A failure inside the AC check (an exception from a power-flow worker
  // thread, rethrown after the join) is an error of this run, not a crash.
  try {
    return ldf::run_ldf_ac(system, solver_options, cfg);
  } catch (const std::exception& e) {
    return std::unexpected(Error {
        .code = ErrorCode::SolverError,
        .message = std::format("LinDistFlow AC check failed: {}", e.what()),
    });
  }
}

}  // namespace gtopt
