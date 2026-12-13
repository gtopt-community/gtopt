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

WaterTravelMode resolve_water_travel_mode(const SystemContext& sc,
                                          const WaterTravelFields& f,
                                          bool has_downstream)
{
  if (!sc.options().use_water_travel_time() || !has_downstream
      || f.travel_time.value_or(0.0) <= 0.0)
  {
    return WaterTravelMode::none;
  }
  // Travel times are an hourly-UC feature: never applied under SDDP or
  // cascade (their phase LPs keep the instantaneous network, the data
  // is ignored with one info line).
  if (sc.options().method_type_enum() != MethodType::monolithic) {
    if (first_time_key("water_travel_time:non_monolithic")) {
      SPDLOG_INFO(
          "use_water_travel_time ignored: water travel times apply only "
          "to method = monolithic (hourly UC), not to SDDP / cascade");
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

/// Append the release intervals of one stage starting at `start` [h].
void append_stage_sources(std::vector<WaterReleaseSource>& out,
                          const StageLP& stage,
                          const BIndexHolder<std::vector<ColIndex>>& cols,
                          double start)
{
  double t = start;
  for (auto&& block : stage.blocks()) {
    const double d = block.duration();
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
/// slack is priced at VOLL (`demand_fail_cost`) × this factor.
constexpr double water_transit_energy_factor =
    Reservoir::default_mean_production_factor;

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
  if (link.mode == WaterTravelMode::buffer) {
    add_buffer(
        sc, scenario, stage, lp, link, sources, balance_rows_b, credit, active);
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
    long_blocks = long_blocks || block.duration() > tau;
  }
  const double stage_end = stage.total_duration();

  // ... then earlier stages of the same phase until τ hours are covered.
  const StageLP* first = &stage;
  double first_start = 0.0;
  while (first_start > -tau) {
    const auto [prev, prev_phase] = sc.prev_stage(*first);
    if (prev == nullptr || prev_phase != nullptr) {
      break;
    }
    const auto it = m_sources_.find(std::tuple {scen_uid, prev->uid()});
    if (it == m_sources_.end()) {
      break;  // the link was not built on that stage
    }
    first_start -= prev->total_duration();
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
      } else if (prev_phase != nullptr && active(*prev)) {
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
      }
      // else: the link was out of service before — empty channel.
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
    const double t1 = t + block.duration();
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
      act.push_back(active(s) ? True : False);
    }
    const double s0 = conv * k * link.initial_transit_flow.value_or(0.0);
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
      row[ecols.at(buid)] = -1.0 / (conv * k);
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
