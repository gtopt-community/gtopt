/**
 * @file      water_travel_route.cpp
 * @brief     Shared LP routing (travel time) of a water link
 * @date      Tue Dec  8 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Lag (exact time-overlap translation) and linear-reservoir buffer
 * routing, shared by WaterwayLP, TurbineLP, ReservoirLP (spill) and
 * FlowRightLP (return / bypass).
 */

#include <cmath>
#include <cstddef>
#include <format>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

#include <gtopt/input_context.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reservoir.hpp>
#include <gtopt/state_chain.hpp>
#include <gtopt/state_variable.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/warn_once.hpp>
#include <gtopt/water_travel.hpp>
#include <gtopt/water_travel_route.hpp>

namespace gtopt
{

bool periodic_water_travel_stage(const SystemContext& sc, const StageLP& stage)
{
  return sc.options().periodic_water_travel() && stage.is_periodic()
      && !stage.point_sampling();
}

WaterTravelMode resolve_water_travel_mode(const SystemContext& sc,
                                          const StageLP& stage,
                                          const WaterTravelFields& f,
                                          bool has_downstream)
{
  if (!sc.options().use_water_travel_time() || !has_downstream
      || f.travel_time.value_or(0.0) <= 0.0)
  {
    return WaterTravelMode::none;
  }
  // Periodic stage (typical day / week): the delay wraps around the
  // period inside the stage, no in-transit state, valid under every
  // method (`model_options.periodic_water_travel`).
  if (periodic_water_travel_stage(sc, stage)) {
    return f.mode();
  }
  // SDDP / cascade, periodic wrap off (default): no delay.  On their
  // load-duration (non-periodic) stages in any case: the blocks
  // have no time order, so no delay can be represented; the only
  // consistent long-run effect is the steady state (arrival = release),
  // i.e. the instantaneous link.  A documented no-op, said once.
  if (sc.options().method_type_enum() != MethodType::monolithic) {
    if (first_time_key("water_travel_time:non_periodic")) {
      SPDLOG_INFO(
          "use_water_travel_time: under method = {} water travel times "
          "apply only to periodic stages (Stage.periodic / period_hours) "
          "with model_options.periodic_water_travel = true; the links of "
          "the other stages (first: uid {}) stay instantaneous (the "
          "steady state of a delay)",
          enum_name(sc.options().method_type_enum()),
          stage.uid());
    }
    return WaterTravelMode::none;
  }
  return f.mode();
}

namespace
{

/// Release interval of one source column [h, stage-relative].
struct WaterReleaseSource
{
  double t0 {0.0};
  double t1 {0.0};
  ColIndex col {unknown_index};
};

/// Coefficients below this are dropped (pure numerical dust of the
/// interval arithmetic; a real weight is a fraction of an hour / block).
constexpr double water_travel_coef_eps = 1e-12;

/// Real length of a stage [h]: the sum of its blocks' real time steps
/// (`period_hours` when the stage is a typical period, #1214).
[[nodiscard]] double real_stage_hours(const StageLP& stage)
{
  double h = 0.0;
  for (auto&& block : stage.blocks()) {
    h += stage.real_duration(block);
  }
  return h;
}

/// Append the release intervals of one stage starting at `start` [h].
/// The timeline is REAL time: on a typical-period stage a block's
/// duration is its weight (× repetitions), not its time step, and the
/// travel time τ is in real hours (#1214).
void append_stage_sources(std::vector<WaterReleaseSource>& out,
                          const StageLP& stage,
                          const BIndexHolder<std::vector<ColIndex>>& cols,
                          double start)
{
  double t = start;
  for (auto&& block : stage.blocks()) {
    const double d = stage.real_duration(block);
    if (const auto it = cols.find(block.uid()); it != cols.end()) {
      for (const auto& col : it->second) {
        out.push_back({.t0 = t, .t1 = t + d, .col = col});
      }
    }
    t += d;
  }
}

/// Energy-equivalent factor [MWh/hm³] of a water-in-transit state: the
/// water carries the energy it will produce downstream, priced like a
/// reservoir's state at the default production factor; its elastic
/// slack is priced at VOLL (`demand_fail_cost`) × this factor.  The
/// production factor is in MW/(m³/s): one hm³ is 1 / 0.0036 m³/s·h, so
/// the factor is pf / 0.0036 (≈ 1389 MWh/hm³), not the bare pf.
constexpr double water_transit_energy_factor =
    Reservoir::default_mean_production_factor / water_travel_hm3_per_m3s_h;

/// Routing-buffer time constant k = τ / n [h] in the time base of the
/// buffer's StorageLP balance on @p stage (#1214).  The balance
/// steps a block by its WEIGHT (`duration`) on a typical-period stage
/// (`period_hours`), except under `model_options.periodic_storage`, where
/// it runs one period on real time steps (StorageLP `dc_stage_scale`).
/// The implicit-Euler step S·(1 + Δ/k′) must use Δ/k′ = real Δt / k, so
/// k′ = k / κ on a weighted stage (κ = period_hours / duration).
[[nodiscard]] double buffer_time_constant(const SystemContext& sc,
                                          const StageLP& stage,
                                          double k_real)
{
  const bool real_steps =
      sc.options().periodic_storage() && stage.is_periodic();
  return real_steps ? k_real : k_real / stage.time_scale();
}

/// Add `coef` to `row[col]` (a column may appear for several blocks,
/// e.g. a stage-uniform FlowRight release).
void add_coef(SparseRow& row, ColIndex col, double coef)
{
  row[col] += coef;
}

}  // namespace

void WaterTravelRoute::add_to_lp(SystemContext& sc,
                                 const ScenarioLP& scenario,
                                 const StageLP& stage,
                                 LinearProblem& lp,
                                 const Link& link,
                                 const SourceCols& sources,
                                 const BIndexHolder<RowIndex>& balance_rows_b,
                                 double credit,
                                 const ActiveFn& active)
{
  m_sources_[std::tuple {scenario.uid(), stage.uid()}] = sources;
  const bool periodic = periodic_water_travel_stage(sc, stage);
  if (link.mode == WaterTravelMode::buffer) {
    if (periodic) {
      add_buffer_periodic(
          sc, scenario, stage, lp, link, sources, balance_rows_b, credit);
    } else {
      add_buffer(sc,
                 scenario,
                 stage,
                 lp,
                 link,
                 sources,
                 balance_rows_b,
                 credit,
                 active);
    }
  } else if (periodic) {
    add_lag_periodic(
        sc, scenario, stage, lp, link, sources, balance_rows_b, credit);
  } else {
    add_lag(
        sc, scenario, stage, lp, link, sources, balance_rows_b, credit, active);
  }
}

// ── lag mode ────────────────────────────────────────────────────────────
//
// Water released at rate q_j over [s_j, e_j] arrives τ hours later.  The
// arrival in block b = [t0, t1] is the release over [t0 − τ, t1 − τ]:
//
//   a_b = Σ_j q_j · |[t0−τ, t1−τ] ∩ [s_j, e_j]| / (t1 − t0)
//       + V_in · |[t0−τ, t1−τ] ∩ [P−τ, P]| / ((t1 − t0) · 0.0036 · τ)
//
// Sources are the blocks of this stage and of the earlier stages of the
// same phase (same LP).  The water in transit when that chain opens at
// time P (horizon start, phase start, first active stage) is the volume
// V_in [hm³], spread uniformly over the τ hours before P — exact for a
// steady-state history (`initial_transit_flow`), mass-exact elsewhere.
// The volume still in transit at the stage end D is the release of the
// last τ hours, carried as the `transit` state variable.
void WaterTravelRoute::add_lag(SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp,
                               const Link& link,
                               const SourceCols& sources,
                               const BIndexHolder<RowIndex>& balance_rows_b,
                               double credit,
                               const ActiveFn& active)
{
  constexpr double conv = water_travel_hm3_per_m3s_h;
  const auto cname = link.class_name.full_name();
  const auto& names = *link.names;
  const double tau = link.travel_time;
  const auto scen_uid = scenario.uid();
  const auto st_key = std::tuple {scen_uid, stage.uid()};
  const auto stg_ctx = make_stage_context(scen_uid, stage.uid());

  // Sources: this stage's blocks from t = 0 ...
  std::vector<WaterReleaseSource> srcs;
  append_stage_sources(srcs, stage, sources, 0.0);
  bool long_blocks = false;
  for (auto&& block : stage.blocks()) {
    long_blocks = long_blocks || stage.real_duration(block) > tau;
  }
  const double stage_end = real_stage_hours(stage);

  // ... then earlier stages of the same phase until τ hours are covered.
  const StageLP* first = &stage;
  double first_start = 0.0;
  while (first_start > -tau) {
    const auto [prev, prev_phase] = sc.prev_stage(*first);
    if (prev == nullptr || prev_phase != nullptr) {
      break;
    }
    const auto prev_key = std::tuple {scen_uid, prev->uid()};
    if (m_periodic_transit_cols_.contains(prev_key)) {
      break;  // a periodic stage: its steady transit X is handed over
    }
    const auto it = m_sources_.find(prev_key);
    if (it == m_sources_.end()) {
      break;  // the link was not built on that stage
    }
    first_start -= real_stage_hours(*prev);
    append_stage_sources(srcs, *prev, it->second, first_start);
    first = prev;
  }

  if (long_blocks) {
    warn_once_per_key(
        std::format(
            "{}:{}:{}:travel_time_long_blocks", cname, link.uid, names.arrival),
        "{} {}: some blocks are longer than travel_time = {} h; the lag is "
        "applied by time overlap (part of a block's release arrives in the "
        "same block).  Logged once per element.",
        cname,
        link.uid,
        tau);
  }

  // Incoming in-transit water of the chain start.
  TransitIn transit_in {};
  const bool needs_in = first_start > -tau;
  if (needs_in) {
    if (first == &stage) {
      const auto [prev, prev_phase] = sc.prev_stage(stage);
      if (prev == nullptr) {
        if (!link.initial_transit_flow.has_value()) {
          warn_once_per_key(
              std::format("{}:{}:{}:initial_transit_flow",
                          cname,
                          link.uid,
                          names.arrival),
              "{} {}: travel_time = {} h but initial_transit_flow is unset; "
              "the channel starts empty (no water in transit at the "
              "horizon start).",
              cname,
              link.uid,
              tau);
        }
        transit_in.value = conv * tau * link.initial_transit_flow.value_or(0.0);
      } else if (prev_phase != nullptr && active(*prev)
                 && !periodic_water_travel_stage(sc, *prev))
      {
        // Carried in from the previous phase (shared helper with
        // StorageLP's `sini`, state_chain.hpp).
        transit_in.col = add_phase_state_ini_col(
            sc,
            lp,
            {
                .lowb = -LinearProblem::DblMax,
                .uppb = LinearProblem::DblMax,
                .class_name = cname,
                .variable_name = names.transit_ini,
                .variable_uid = link.uid,
                .context = stg_ctx,
            },
            // NOLINTNEXTLINE(readability-suspicious-call-argument)
            StateVariable::key(
                scenario, *prev, link.class_name, link.uid, names.transit));
      } else if (const auto pit =
                     m_periodic_transit_cols_.find({scen_uid, prev->uid()});
                 prev_phase == nullptr && pit != m_periodic_transit_cols_.end())
      {
        // The previous stage of this LP is periodic: the water in
        // transit at its end is the steady volume X of its period.
        transit_in.col = pit->second;
      }
      // else: the link was out of service before, or the previous phase
      // ends on a periodic stage (no state crosses it) — empty channel.
      m_transit_in_[st_key] = transit_in;
    } else if (const auto it = m_transit_in_.find({scen_uid, first->uid()});
               it != m_transit_in_.end())
    {
      transit_in = it->second;
    }
  }
  const double in_t0 = first_start - tau;
  const double in_t1 = first_start;

  // Arrival columns + rows.
  BIndexHolder<ColIndex> acols;
  BIndexHolder<RowIndex> arows;
  double t = 0.0;
  for (auto&& block : stage.blocks()) {
    const auto buid = block.uid();
    const double t0 = t;
    const double t1 = t + stage.real_duration(block);
    t = t1;

    const auto brow_it = balance_rows_b.find(buid);
    if (brow_it == balance_rows_b.end()) {
      continue;
    }

    const auto ctx = make_block_context(scen_uid, stage.uid(), buid);
    const auto acol = lp.add_col({
        .lowb = -LinearProblem::DblMax,
        .uppb = LinearProblem::DblMax,
        .class_name = cname,
        .variable_name = names.arrival,
        .variable_uid = link.uid,
        .context = ctx,
    });
    auto row = SparseRow {
        .class_name = cname,
        .constraint_name = names.arrival,
        .variable_uid = link.uid,
        .context = ctx,
    };
    row[acol] = 1.0;
    for (const auto& src : srcs) {
      const double w = lag_weight(t0, t1, src.t0, src.t1, tau);
      if (w > water_travel_coef_eps) {
        add_coef(row, src.col, -w);
      }
    }
    double rhs = 0.0;
    if (needs_in) {
      const double w = lag_weight(t0, t1, in_t0, in_t1, tau) / (conv * tau);
      if (w > water_travel_coef_eps) {
        if (transit_in.col.has_value()) {
          row[*transit_in.col] = -w;
        } else {
          rhs = w * transit_in.value;
        }
      }
    }
    arows[buid] = lp.add_row(std::move(row.equal(rhs)));
    acols[buid] = acol;
    lp.row_at(brow_it->second)[acol] = credit;
  }

  // Water in transit at the stage end: the release of the last τ hours.
  const auto xcol = lp.add_col({
      .lowb = -LinearProblem::DblMax,
      .uppb = LinearProblem::DblMax,
      .class_name = cname,
      .variable_name = names.transit,
      .variable_uid = link.uid,
      .context = stg_ctx,
  });
  auto xrow = SparseRow {
      .class_name = cname,
      .constraint_name = names.transit,
      .variable_uid = link.uid,
      .context = stg_ctx,
  };
  xrow[xcol] = 1.0;
  const double end_t0 = stage_end - tau;
  for (const auto& src : srcs) {
    const double ov = interval_overlap(end_t0, stage_end, src.t0, src.t1);
    if (ov > water_travel_coef_eps) {
      add_coef(xrow, src.col, -conv * ov);
    }
  }
  double xrhs = 0.0;
  if (needs_in) {
    const double ov = interval_overlap(end_t0, stage_end, in_t0, in_t1) / tau;
    if (ov > water_travel_coef_eps) {
      if (transit_in.col.has_value()) {
        xrow[*transit_in.col] = -ov;
      } else {
        xrhs = ov * transit_in.value;
      }
    }
  }
  m_transit_rows_[st_key] = lp.add_row(std::move(xrow.equal(xrhs)));
  m_transit_cols_[st_key] = xcol;
  sc.add_state_col(
      lp,
      // NOLINTNEXTLINE(readability-suspicious-call-argument)
      StateVariable::key(
          scenario, stage, link.class_name, link.uid, names.transit),
      xcol,
      /*var_scale=*/lp.get_col_scale(xcol),
      stg_ctx,
      water_transit_energy_factor);

  m_arrival_cols_[st_key] = std::move(acols);
  m_arrival_rows_[st_key] = std::move(arows);
}

// ── lag mode on a periodic stage ────────────────────────────────────────
//
// The blocks of a periodic stage (typical day / week, real length P) are
// one period of a regime that repeats: the release history before the
// stage start is the period itself.  The arrival in block b = [t0, t1]
// is the release over [t0 − τ, t1 − τ] taken modulo P:
//
//   a_b = Σ_j q_j · Σ_{m ≥ 0} |[t0−τ, t1−τ] ∩ [s_j − mP, e_j − mP]|
//                             / (t1 − t0)
//
// — the lag rows of `add_lag` with the stage's own blocks repeated at
// offsets −mP, m = 0..⌈τ/P⌉, as sources.  τ ≥ P folds by itself (the
// steady arrival only sees τ mod P).  No V_in and no state variable:
// per period the water arriving equals the water released.  The column
// X = 0.0036 · Σ_j q_j |[P−τ, P] ∩ copies of j| is the steady volume in
// transit at the period boundary (output `transit`, and the incoming
// transit of a chronological stage that follows in the same LP); it is
// not a state variable, so SDDP / cascade cuts keep their dimension.
void WaterTravelRoute::add_lag_periodic(
    SystemContext& /*sc*/,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp,
    const Link& link,
    const SourceCols& sources,
    const BIndexHolder<RowIndex>& balance_rows_b,
    double credit)
{
  constexpr double conv = water_travel_hm3_per_m3s_h;
  const auto cname = link.class_name.full_name();
  const auto& names = *link.names;
  const double tau = link.travel_time;
  const auto scen_uid = scenario.uid();
  const auto st_key = std::tuple {scen_uid, stage.uid()};
  const auto stg_ctx = make_stage_context(scen_uid, stage.uid());

  const double period = real_stage_hours(stage);
  if (!(period > 0.0)) {
    throw std::invalid_argument(
        std::format("{} {}: periodic stage {} has no real length; the "
                    "travel time cannot wrap around its period",
                    cname,
                    link.uid,
                    stage.uid()));
  }
  if (tau >= period) {
    warn_once_per_key(
        std::format(
            "{}:{}:{}:travel_time_folded", cname, link.uid, names.arrival),
        "{} {}: travel_time = {} h is not shorter than the {} h period of "
        "periodic stage {}; the delay is folded modulo the period (exact "
        "for the periodic regime: the steady arrival only sees the "
        "remainder).  Logged once per element.",
        cname,
        link.uid,
        tau,
        period,
        stage.uid());
  }

  // Sources: the period itself at offsets 0, −P, ..., −⌈τ/P⌉·P.
  const auto ncopies = static_cast<int>(std::ceil(tau / period));
  std::vector<WaterReleaseSource> srcs;
  for (int m = 0; m <= ncopies; ++m) {
    append_stage_sources(srcs, stage, sources, -m * period);
  }

  BIndexHolder<ColIndex> acols;
  BIndexHolder<RowIndex> arows;
  double t = 0.0;
  for (auto&& block : stage.blocks()) {
    const auto buid = block.uid();
    const double t0 = t;
    const double t1 = t + stage.real_duration(block);
    t = t1;

    const auto brow_it = balance_rows_b.find(buid);
    if (brow_it == balance_rows_b.end()) {
      continue;
    }

    const auto ctx = make_block_context(scen_uid, stage.uid(), buid);
    const auto acol = lp.add_col({
        .lowb = -LinearProblem::DblMax,
        .uppb = LinearProblem::DblMax,
        .class_name = cname,
        .variable_name = names.arrival,
        .variable_uid = link.uid,
        .context = ctx,
    });
    auto row = SparseRow {
        .class_name = cname,
        .constraint_name = names.arrival,
        .variable_uid = link.uid,
        .context = ctx,
    };
    row[acol] = 1.0;
    for (const auto& src : srcs) {
      const double w = lag_weight(t0, t1, src.t0, src.t1, tau);
      if (w > water_travel_coef_eps) {
        add_coef(row, src.col, -w);
      }
    }
    arows[buid] = lp.add_row(std::move(row.equal(0.0)));
    acols[buid] = acol;
    lp.row_at(brow_it->second)[acol] = credit;
  }

  // Steady volume in transit at the period boundary (not a state).
  const auto xcol = lp.add_col({
      .lowb = -LinearProblem::DblMax,
      .uppb = LinearProblem::DblMax,
      .class_name = cname,
      .variable_name = names.transit,
      .variable_uid = link.uid,
      .context = stg_ctx,
  });
  auto xrow = SparseRow {
      .class_name = cname,
      .constraint_name = names.transit,
      .variable_uid = link.uid,
      .context = stg_ctx,
  };
  xrow[xcol] = 1.0;
  for (const auto& src : srcs) {
    const double ov = interval_overlap(period - tau, period, src.t0, src.t1);
    if (ov > water_travel_coef_eps) {
      add_coef(xrow, src.col, -conv * ov);
    }
  }
  m_transit_rows_[st_key] = lp.add_row(std::move(xrow.equal(0.0)));
  m_transit_cols_[st_key] = xcol;
  m_periodic_transit_cols_[st_key] = xcol;

  m_arrival_cols_[st_key] = std::move(acols);
  m_arrival_rows_[st_key] = std::move(arows);
}

// ── buffer mode ─────────────────────────────────────────────────────────
//
// A cascade of n linear reservoirs (Nash), k = τ / n hours each.  Every
// reservoir i is a storage of the common base (WaterTravelBufferLP =
// StorageLP<ObjectLP<WaterTravelBuffer>>, S in hm³, flows in m³/s) with
// inflow I_i and outflow Q_i:
//
//   StorageLP balance:  S_{i,b} = S_{i,b−1} + 0.0036·d·(I_{i,b} − Q_{i,b})
//   outflow law (here): Q_{i,b} − S_{i,b} / (0.0036·k) = 0
//   I_{1,b} = q_b,   I_{i,b} = Q_{i−1,b},   a_b = Q_{n,b}
//
// which is the implicit-Euler step S_{i,b}·(1 + d/k) = S_{i,b−1} +
// 0.0036·d·I_{i,b}.  Mass-conserving; the mean delay of the cascade is τ
// and the wave is attenuated.  The start level, the cross-phase state
// (`efin` / `sini`), its VOLL-priced energy factor, scaling and duals are
// StorageLP's; at the horizon start S_i = eini = 0.0036·k·
// initial_transit_flow (steady state).
void WaterTravelRoute::add_buffer(SystemContext& sc,
                                  const ScenarioLP& scenario,
                                  const StageLP& stage,
                                  LinearProblem& lp,
                                  const Link& link,
                                  const SourceCols& sources,
                                  const BIndexHolder<RowIndex>& balance_rows_b,
                                  double credit,
                                  const ActiveFn& active)
{
  constexpr double conv = water_travel_hm3_per_m3s_h;
  static constexpr std::string_view FoutName {"fout"};
  static constexpr std::string_view OutflowName {"outflow"};
  const auto cname = link.class_name.full_name();
  const auto& names = *link.names;
  const auto& classes = *link.buffer_classes;
  const double tau = link.travel_time;
  const auto nbuf = static_cast<std::size_t>(link.buffers);
  const double k = tau / static_cast<double>(nbuf);
  const auto scen_uid = scenario.uid();
  const auto st_key = std::tuple {scen_uid, stage.uid()};

  if (sc.prev_stage(stage).first == nullptr
      && !link.initial_transit_flow.has_value())
  {
    warn_once_per_key(
        std::format(
            "{}:{}:{}:initial_transit_flow", cname, link.uid, names.arrival),
        "{} {}: travel_time = {} h but initial_transit_flow is unset; the "
        "routing buffers start empty.",
        cname,
        link.uid,
        tau);
  }

  // The buffer storages, once per link: active where the link is (both
  // ends in service), starting at the steady state of
  // initial_transit_flow.
  if (m_buffers_.empty()) {
    const InputContext ic(sc);
    std::vector<IntBool> act;
    act.reserve(sc.simulation().stages().size());
    for (const auto& s : sc.simulation().stages()) {
      // Periodic stages route the link without the buffer storages
      // (add_buffer_periodic): the storages skip them, and a
      // chronological stage after one restarts from `eini`.
      act.push_back(active(s) && !periodic_water_travel_stage(sc, s) ? True
                                                                     : False);
    }
    // Steady state of the first stage's balance time base.
    const double k0 = sc.simulation().stages().empty()
        ? k
        : buffer_time_constant(sc, sc.simulation().stages().front(), k);
    const double s0 = conv * k0 * link.initial_transit_flow.value_or(0.0);
    m_buffers_.reserve(nbuf);
    for (std::size_t i = 0; i < nbuf; ++i) {
      m_buffers_.emplace_back(
          WaterTravelBuffer {
              .uid = link.uid,
              .name = std::format("{}_{}", cname, names.buffer.at(i)),
              .active = Active {act},
              .eini = s0,
          },
          ic,
          classes.at(i));
    }
  }

  const auto& blocks = stage.blocks();
  BIndexHolder<ColIndex> inflow;  // I_1: the first release column
  for (auto&& block : blocks) {
    if (const auto it = sources.find(block.uid());
        it != sources.end() && !it->second.empty())
    {
      inflow[block.uid()] = it->second.front();
    }
  }

  const double k_stage = buffer_time_constant(sc, stage, k);
  for (std::size_t i = 0; i < nbuf; ++i) {
    const auto& bcls = classes.at(i);
    auto& buffer = m_buffers_.at(i);

    BIndexHolder<ColIndex> fouts;
    for (auto&& block : blocks) {
      fouts[block.uid()] = lp.add_col({
          .class_name = bcls.full_name(),
          .variable_name = FoutName,
          .variable_uid = link.uid,
          .context = make_block_context(scen_uid, stage.uid(), block.uid()),
      });
    }

    const StorageOptions opts {
        .use_state_variable = true,
        .daily_cycle = false,
        .class_name = bcls.full_name(),
        .variable_uid = link.uid,
        .energy_scale = sc.options().variable_scale_map().lookup(
            bcls.full_name(), WaterTravelBufferLP::EnergyName, link.uid),
        .energy_equivalent_factor = water_transit_energy_factor,
        .integration = StorageIntegration {},
    };
    if (!buffer.add_to_lp(
            bcls,
            /*ampl_class=*/ {},
            sc,
            scenario,
            stage,
            lp,
            conv,
            inflow,
            [](BlockUid) { return 1.0; },
            fouts,
            [](BlockUid) { return 1.0; },
            LinearProblem::DblMax,
            std::nullopt,
            std::nullopt,
            std::nullopt,
            opts))
    {
      throw std::runtime_error(std::format(
          "{} {}: routing buffer {} failed to build", cname, link.uid, i + 1));
    }

    const auto& ecols = buffer.energy_cols_at(scenario, stage);
    const auto& erows = buffer.energy_rows_at(scenario, stage);

    // A link with several release columns (FlowRight return + bypass):
    // the first is the storage's finp; the others enter its balance with
    // the same coefficient.
    if (i == 0) {
      for (auto&& block : blocks) {
        const auto it = sources.find(block.uid());
        if (it == sources.end() || it->second.size() < 2) {
          continue;
        }
        auto& row = lp.row_at(erows.at(block.uid()));
        const double coef = row[it->second.front()];
        for (std::size_t j = 1; j < it->second.size(); ++j) {
          row[it->second[j]] += coef;
        }
      }
    }

    // Linear outflow law of the buffer.
    for (auto&& block : blocks) {
      const auto buid = block.uid();
      auto row = SparseRow {
          .class_name = bcls.full_name(),
          .constraint_name = OutflowName,
          .variable_uid = link.uid,
          .context = make_block_context(scen_uid, stage.uid(), buid),
      };
      row[fouts.at(buid)] = 1.0;
      row[ecols.at(buid)] = -1.0 / (conv * k_stage);
      m_outflow_rows_.at(i)[st_key][buid] =
          lp.add_row(std::move(row.equal(0.0)));
    }

    m_buffer_cols_.at(i)[st_key] = ecols;
    m_buffer_rows_.at(i)[st_key] = erows;
    inflow = std::move(fouts);  // I_{i+1} = Q_i
  }

  // Arrival = outflow of the last buffer, credited downstream.
  BIndexHolder<ColIndex> acols;
  for (auto&& block : blocks) {
    const auto buid = block.uid();
    const auto brow_it = balance_rows_b.find(buid);
    if (brow_it == balance_rows_b.end()) {
      continue;
    }
    const auto acol = inflow.at(buid);
    lp.row_at(brow_it->second)[acol] = credit;
    acols[buid] = acol;
  }
  m_arrival_cols_[st_key] = std::move(acols);
}

// ── buffer mode on a periodic stage ─────────────────────────────────────
//
// The Nash cascade of `add_buffer` in its periodic steady state: the
// level before the first block of the period is the level after its last
// block (S_{i,−1} := S_{i,N−1}), so
//
//   S_{i,b} − S_{i,(b−1) mod N} − 0.0036·Δ_b·(I_{i,b} − Q_{i,b}) = 0
//   Q_{i,b} − S_{i,b} / (0.0036·k) = 0
//
// on REAL time steps Δ_b (one period), k = τ / n real hours.  The
// circulant system has one periodic solution for every release profile
// (k > 0); summing the balance over the period gives
// Σ_b Δ_b I_{1,b} = Σ_b Δ_b Q_{n,b}: per period the water arriving
// equals the water released.  The levels are stage-local LP columns of
// the buffer classes (no StorageLP: a periodic buffer has no start level,
// no end state and no cross-stage chain), so no state variable is added.
void WaterTravelRoute::add_buffer_periodic(
    SystemContext& /*sc*/,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp,
    const Link& link,
    const SourceCols& sources,
    const BIndexHolder<RowIndex>& balance_rows_b,
    double credit)
{
  constexpr double conv = water_travel_hm3_per_m3s_h;
  static constexpr std::string_view FoutName {"fout"};
  static constexpr std::string_view OutflowName {"outflow"};
  const auto& classes = *link.buffer_classes;
  const double tau = link.travel_time;
  const auto nbuf = static_cast<std::size_t>(link.buffers);
  const double k = tau / static_cast<double>(nbuf);
  const auto scen_uid = scenario.uid();
  const auto st_key = std::tuple {scen_uid, stage.uid()};
  const auto& blocks = stage.blocks();
  const auto nblocks = blocks.size();

  // I_1: every release column of the block, coefficient 1 each.
  std::vector<std::vector<ColIndex>> inflow(nblocks);
  for (std::size_t b = 0; b < nblocks; ++b) {
    if (const auto it = sources.find(blocks[b].uid()); it != sources.end()) {
      inflow[b] = it->second;
    }
  }

  BIndexHolder<ColIndex> last_fouts;
  for (std::size_t i = 0; i < nbuf; ++i) {
    const auto bcls = classes.at(i).full_name();

    std::vector<ColIndex> scols;
    std::vector<ColIndex> fouts;
    scols.reserve(nblocks);
    fouts.reserve(nblocks);
    for (auto&& block : blocks) {
      const auto ctx = make_block_context(scen_uid, stage.uid(), block.uid());
      scols.push_back(lp.add_col({
          .class_name = bcls,
          .variable_name = WaterTravelBufferLP::EnergyName,
          .variable_uid = link.uid,
          .context = ctx,
      }));
      fouts.push_back(lp.add_col({
          .class_name = bcls,
          .variable_name = FoutName,
          .variable_uid = link.uid,
          .context = ctx,
      }));
    }

    BIndexHolder<ColIndex> level_cols;
    BIndexHolder<RowIndex> balance_rows;
    for (std::size_t b = 0; b < nblocks; ++b) {
      const auto buid = blocks[b].uid();
      const auto ctx = make_block_context(scen_uid, stage.uid(), buid);
      const double dt = stage.real_duration(blocks[b]);

      // Balance: S_b − S_{b−1 mod N} − 0.0036·Δ·(I_b − Q_b) = 0.
      auto row = SparseRow {
          .class_name = bcls,
          .constraint_name = WaterTravelBufferLP::EnergyBalanceName,
          .variable_uid = link.uid,
          .context = ctx,
      };
      if (nblocks > 1) {
        row[scols[b]] = 1.0;
        row[scols[(b + nblocks - 1) % nblocks]] = -1.0;
      }
      for (const auto col : inflow[b]) {
        add_coef(row, col, -conv * dt);
      }
      row[fouts[b]] = conv * dt;
      balance_rows[buid] = lp.add_row(std::move(row.equal(0.0)));

      // Linear outflow law: Q_b − S_b / (0.0036·k) = 0.
      auto orow = SparseRow {
          .class_name = bcls,
          .constraint_name = OutflowName,
          .variable_uid = link.uid,
          .context = ctx,
      };
      orow[fouts[b]] = 1.0;
      orow[scols[b]] = -1.0 / (conv * k);
      m_outflow_rows_.at(i)[st_key][buid] =
          lp.add_row(std::move(orow.equal(0.0)));
      level_cols[buid] = scols[b];
    }

    m_buffer_cols_.at(i)[st_key] = std::move(level_cols);
    m_buffer_rows_.at(i)[st_key] = std::move(balance_rows);
    // I_{i+1} = Q_i
    last_fouts.clear();
    for (std::size_t b = 0; b < nblocks; ++b) {
      inflow[b] = {fouts[b]};
      last_fouts[blocks[b].uid()] = fouts[b];
    }
  }

  // Arrival = outflow of the last buffer, credited downstream.
  BIndexHolder<ColIndex> acols;
  for (auto&& block : blocks) {
    const auto buid = block.uid();
    const auto brow_it = balance_rows_b.find(buid);
    if (brow_it == balance_rows_b.end()) {
      continue;
    }
    const auto acol = last_fouts.at(buid);
    lp.row_at(brow_it->second)[acol] = credit;
    acols[buid] = acol;
  }
  m_arrival_cols_[st_key] = std::move(acols);
}

void WaterTravelRoute::add_to_output(OutputContext& out,
                                     std::string_view cname,
                                     const Id& id,
                                     const WaterTravelNames& names) const
{
  out.add_col_sol(cname, names.arrival, id, m_arrival_cols_);
  out.add_col_sol(cname, names.transit, id, m_transit_cols_);
  for (std::size_t i = 0; i < m_buffer_cols_.size(); ++i) {
    if (!m_buffer_cols_.at(i).empty()) {
      out.add_col_sol(cname, names.buffer.at(i), id, m_buffer_cols_.at(i));
      // Value of the water in buffer i (the StorageLP balance dual).
      out.add_row_dual(cname, names.buffer.at(i), id, m_buffer_rows_.at(i));
    }
  }
}

}  // namespace gtopt
