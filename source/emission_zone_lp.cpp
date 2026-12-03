/**
 * @file      emission_zone_lp.cpp
 * @brief     LP-active wiring for EmissionZone — cap row only
 * @date      2026-05-18
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The per-block `production` column and `balance` row have been
 * substituted out: every emission contribution is wired directly on
 * the generator dispatch column by `EmissionSourceLP`, using the
 * per-block scalar
 *
 *   α_{s,b}  =  weight_z,p · (1 − capture_s,p) · (rate_s + upstream_s) · dur_b
 *
 * (see `emission_source_lp.cpp`).  This file therefore only owns the
 * optional **cap row** (and its slack column for soft caps).
 *
 * Per (scenario, stage), if `cap` is set:
 *
 *   row[cap]:  Σ_b Σ_{s ∈ sources(z)} α_{s,b} · gen_{s,b}  ≤  cap
 *              (+ slack with cap_cost penalty when cap_cost set)
 *
 * The cap row is created empty here — `EmissionSourceLP::add_to_lp`
 * runs afterwards and stamps the per-block α coefficients on the
 * matching generator dispatch columns.  Cap coverage when an
 * allowance pool is configured is mediated by the pool's banked SoC
 * instead, so the per-stage cap row is skipped on those zones.
 */

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <format>
#include <limits>
#include <ranges>
#include <variant>

#include <gtopt/cost_helper.hpp>
#include <gtopt/emission_zone_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/state_variable.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/warn_once.hpp>
#include <spdlog/spdlog.h>

namespace gtopt
{

std::expected<CapWindowSpec, std::string> parse_cap_window(const SingleId& spec)
{
  constexpr std::string_view accepted =
      R"(a positive stage count, "annual", "monthly" or "horizon")";
  const auto from_count =
      [&](long long n) -> std::expected<CapWindowSpec, std::string>
  {
    if (n <= 0 || n > std::numeric_limits<Int>::max()) {
      return std::unexpected(
          std::format("cap_window {} is not {}", n, accepted));
    }
    return CapWindowSpec {
        .kind = CapWindowKind::stages,
        .count = static_cast<Int>(n),
    };
  };
  if (const auto* n = std::get_if<Uid>(&spec)) {
    return from_count(*n);
  }
  std::string key = std::get<Name>(spec);
  std::ranges::transform(key,
                         key.begin(),
                         [](unsigned char c)
                         { return static_cast<char>(std::tolower(c)); });
  if (key == "annual" || key == "year" || key == "yearly") {
    return CapWindowSpec {.kind = CapWindowKind::annual};
  }
  if (key == "monthly" || key == "month") {
    return CapWindowSpec {.kind = CapWindowKind::monthly};
  }
  if (key == "horizon") {
    return CapWindowSpec {.kind = CapWindowKind::horizon};
  }
  long long n = 0;
  const auto* first = key.data();
  const auto* last = first + key.size();
  if (const auto [ptr, ec] = std::from_chars(first, last, n);
      !key.empty() && ec == std::errc {} && ptr == last)
  {
    return from_count(n);
  }
  return std::unexpected(
      std::format("cap_window \"{}\" is not {}", key, accepted));
}

std::vector<int> cap_window_indices(const CapWindowSpec& spec,
                                    std::span<const StageCalendar> stages)
{
  std::vector<int> out(stages.size(), 0);
  if (spec.kind == CapWindowKind::horizon || stages.empty()) {
    return out;
  }
  if (spec.kind == CapWindowKind::stages) {
    const auto n = std::max<Int>(spec.count, 1);
    for (std::size_t i = 0; i < stages.size(); ++i) {
      out[i] = static_cast<int>(static_cast<Int>(i) / n);
    }
    return out;
  }
  const bool all_months = std::ranges::all_of(
      stages, [](const StageCalendar& c) { return c.month.has_value(); });
  if (all_months) {
    int window = 0;
    for (std::size_t i = 1; i < stages.size(); ++i) {
      const int prev = stages[i - 1].month.value_or(0);
      const int cur = stages[i].month.value_or(0);
      const bool new_window =
          spec.kind == CapWindowKind::annual ? cur < prev : cur != prev;
      window += new_window ? 1 : 0;
      out[i] = window;
    }
    return out;
  }
  // No calendar months: place each stage by its start time.  A small
  // tolerance keeps a stage that starts exactly on a boundary (up to
  // rounding of the accumulated durations) in the new window.
  const double period =
      spec.kind == CapWindowKind::annual ? hours_per_year : hours_per_year / 12;
  double start = 0.0;
  for (std::size_t i = 0; i < stages.size(); ++i) {
    out[i] = static_cast<int>(std::floor((start / period) + 1e-9));
    start += stages[i].hours;
  }
  return out;
}

double emission_objective_weight(const SystemContext& sc,
                                 const EmissionZoneLP& zone,
                                 StageUid stage)
{
  const auto price = zone.param_price(stage);
  if (!price.has_value()) {
    return 1.0;
  }
  const auto& opts = sc.options();
  const auto& ref_name = opts.emission_slack_zone();
  if (ref_name.has_value() && *ref_name == "none") {
    return *price;
  }
  const auto& zones = sc.elements<EmissionZoneLP>();
  const EmissionZoneLP* ref = nullptr;
  if (ref_name.has_value()) {
    const auto it =
        std::ranges::find_if(zones,
                             [&](const EmissionZoneLP& z)
                             { return z.emission_zone().name == *ref_name; });
    if (it != zones.end()) {
      ref = &*it;
    }
  } else if (zones.size() == 1) {
    ref = &zones.front();
  } else {
    static WarnOnceFlag warned_no_reference;
    warn_once(warned_no_reference,
              "objective_mode=emissions with {} emission zones and no "
              "model_options.emission_slack_zone: each zone is charged its "
              "absolute price and the other objective terms are read at "
              "1 per tCO2-eq",
              zones.size());
  }
  const auto ref_price =
      ref != nullptr ? ref->param_price(stage).value_or(1.0) : 1.0;
  return ref_price > 0.0 ? *price / ref_price : *price;
}

EmissionZoneLP::EmissionZoneLP(const EmissionZone& zone, const InputContext& ic)
    : Base(zone, ic, Element::class_name)
    , cap_(ic, Element::class_name, id(), std::move(object().cap))
    , cap_cost_(ic, Element::class_name, id(), std::move(object().cap_cost))
    , price_(ic, Element::class_name, id(), std::move(object().price))
{
}

bool EmissionZoneLP::add_to_lp(SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp)
{
  if (!is_active(stage)) {
    return true;
  }

  static constexpr std::string_view cname = Element::class_name.full_name();

  const auto& blocks = stage.blocks();
  if (blocks.empty()) {
    return true;
  }

  const auto stage_uid = stage.uid();
  const auto scen_uid = scenario.uid();
  const auto stage_cap = param_cap(stage_uid);
  const auto stage_cap_cost = param_cap_cost(stage_uid);
  const auto pool_fk = emission_zone().allowance_pool;

  // The cap row is only needed when ``cap`` is set AND the zone is
  // not mediated by an allowance pool (in which case the pool's banked
  // SoC plays the role of a multi-stage cap with banking — the source
  // injects its α coefficient directly onto the pool's energy row).
  // Pure reporting-only zones (no cap, no pool) build no LP rows at
  // all.  The per-stage `price` and `emissions_mode` adders likewise
  // require no row of their own — `EmissionSourceLP` adds them onto
  // each generator dispatch column at the same per-block α scale,
  // mirroring the existing CCS opex adder.
  if (has_cap_window() && !pool_fk.has_value()) {
    return add_cap_window_to_lp(sc, scenario, stage, lp);
  }
  if (!stage_cap.has_value() || pool_fk.has_value()) {
    return true;
  }

  SparseRow cap_row {
      // Emission-cap dual is a $/tonne scarcity price (commodity /
      // duration-independent → Energy time-basis).
      .cost_scale_type = ConstraintScaleType::Energy,
      .class_name = cname,
      .constraint_name = CapName,
      .variable_uid = uid(),
      .context = make_stage_context(scen_uid, stage_uid),
  };

  // Soft cap: introduce a slack column with cap_cost penalty so the
  // LP can violate the cap at a (per-ton) cost rather than infeas.
  // The cap row sums an absolute per-block tonnage (Σ_b α_{s,b} ·
  // gen_{s,b}), so the overage slack is itself an absolute tonnage
  // [tons] and its penalty is the per-ton ``cap_cost`` scaled only by
  // probability · discount — NO duration (cf. the `:cap_cost`
  // comment in the legacy code).
  const std::tuple st_key {scen_uid, stage_uid};
  if (stage_cap_cost) {
    const auto slack_cost = *stage_cap_cost
        * CostHelper::cost_factor(scenario.probability_factor(),
                                  stage.discount_factor());
    const auto slack = lp.add_col(SparseCol {
        .lowb = 0.0,
        .cost = slack_cost,
        .cost_scale_type = ConstraintScaleType::Energy,
        .class_name = cname,
        .variable_name = CapSlackName,
        .variable_uid = uid(),
        .context = make_stage_context(scen_uid, stage_uid),
    });
    cap_row[slack] = -1.0;
    cap_slack_cols_[st_key] = slack;
  }

  // The cap row is created EMPTY here — its per-block α generator-
  // column coefficients are stamped by `EmissionSourceLP::add_to_lp`
  // afterwards (it runs later in the visitor order, see
  // `lp_element_types_t`).
  cap_rows_[st_key] = lp.add_row(std::move(cap_row).less_equal(*stage_cap));

  return true;
}

const std::vector<int>& EmissionZoneLP::window_of_stage(const SystemContext& sc)
{
  const auto& stages = sc.simulation().stages();
  if (window_of_stage_.size() == stages.size()) {
    return window_of_stage_;
  }
  // `add_cap_window_to_lp` rejects a malformed cap_window (fail_lp) before
  // asking for the windows, so the parse succeeds here; the default is
  // only the unset-`cap_window` reading (one window per horizon).
  const auto spec =
      parse_cap_window(emission_zone().cap_window.value_or(SingleId {}))
          .value_or(CapWindowSpec {});
  std::vector<StageCalendar> cal;
  cal.reserve(stages.size());
  for (const auto& st : stages) {
    const auto& month = st.stage().month;
    cal.push_back({
        .month = month ? std::optional<int> {static_cast<int>(*month)}
                       : std::nullopt,
        .hours = st.duration(),
    });
  }
  window_of_stage_ = cap_window_indices(spec, cal);
  return window_of_stage_;
}

bool EmissionZoneLP::add_cap_window_to_lp(SystemContext& sc,
                                          const ScenarioLP& scenario,
                                          const StageLP& stage,
                                          LinearProblem& lp)
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto scen_uid = scenario.uid();
  const auto stage_uid = stage.uid();
  const auto st_key = std::tuple {scen_uid, stage_uid};
  const auto stg_ctx = make_stage_context(scen_uid, stage_uid);

  // A malformed cap_window (a typo such as "anual") must not silently
  // widen the budget to the whole horizon: validate_planning rejects it,
  // and a build that skipped validation (library API) fails here too.
  if (const auto& cw = emission_zone().cap_window; cw.has_value()) {
    if (const auto spec = parse_cap_window(*cw); !spec) {
      fail_lp(*this,
              scenario,
              stage,
              {
                  .field = "cap_window",
                  .value = std::visit(
                      [](const auto& v) { return std::format("{}", v); }, *cw),
                  .expected = R"(a positive stage count, "annual", )"
                              R"("monthly" or "horizon")",
                  .detail = spec.error(),
              });
    }
  }
  const auto& windows = window_of_stage(sc);
  const auto gidx = to_size(stage.stage_index());
  const auto window = gidx < windows.size() ? windows[gidx] : 0;
  const bool window_last =
      gidx + 1 >= windows.size() || windows[gidx + 1] != window;

  // Cumulative total at the end of this stage.  Free: a zone whose
  // sources include net-negative emitters may run below zero.
  // `variable_scales` may scale it (class EmissionZone, variable
  // `cumulative`); the cross-phase copy below shares that scale.
  const auto cum = lp.add_col({
      .lowb = -LinearProblem::DblMax,
      .uppb = LinearProblem::DblMax,
      .cost_scale_type = ConstraintScaleType::Energy,
      .class_name = cname,
      .variable_name = CumulativeName,
      .variable_uid = uid(),
      .context = stg_ctx,
  });
  const double cum_scale = lp.col_at(cum).scale;
  cumulative_cols_[st_key] = cum;

  // Incoming cumulative total C_{t−1}: none at a window's first stage
  // (or when the zone was inactive before), the previous stage's column
  // inside a phase, a `cumulative_sini` column linked to the previous
  // phase's state variable across a phase boundary.
  const auto [prev_stage, prev_phase] = sc.prev_stage(stage);
  const bool window_first = prev_stage == nullptr || gidx == 0
      || gidx >= windows.size() || windows[gidx - 1] != window
      || !is_active(*prev_stage);
  std::optional<ColIndex> incoming;
  if (!window_first) {
    if (prev_phase == nullptr) {
      const auto it = cumulative_cols_.find({scen_uid, prev_stage->uid()});
      if (it != cumulative_cols_.end()) {
        incoming = it->second;
      }
    } else {
      incoming = lp.add_col({
          .lowb = -LinearProblem::DblMax,
          .uppb = LinearProblem::DblMax,
          .cost_scale_type = ConstraintScaleType::Energy,
          .scale = cum_scale,
          .class_name = cname,
          .variable_name = CumulativeSiniName,
          .variable_uid = uid(),
          .context = stg_ctx,
      });
      sc.defer_state_link(
          // NOLINTNEXTLINE(readability-suspicious-call-argument)
          StateVariable::key(scenario,
                             *prev_stage,
                             Element::class_name,
                             uid(),
                             CumulativeName),
          *incoming);
    }
  }

  if (!window_last) {
    // The next stage continues the window: carry C_t as a state
    // variable (the SDDP backward pass cuts on it at phase boundaries).
    sc.add_state_col(
        lp,
        // NOLINTNEXTLINE(readability-suspicious-call-argument)
        StateVariable::key(
            scenario, stage, Element::class_name, uid(), CumulativeName),
        cum,
        0.0 /*scost*/,
        cum_scale,
        stg_ctx);
  }

  // Balance C_t − C_{t−1} − Σ α·gen = 0; `EmissionSourceLP` stamps the
  // −α coefficients on the dispatch columns afterwards.  Its dual is the
  // marginal value of one tonne emitted in this stage.
  SparseRow balance {
      .cost_scale_type = ConstraintScaleType::Energy,
      .class_name = cname,
      .constraint_name = CumulativeName,
      .variable_uid = uid(),
      .context = stg_ctx,
  };
  balance[cum] = 1.0;
  if (incoming) {
    balance[*incoming] = -1.0;
  }
  cumulative_rows_[st_key] = lp.add_row(std::move(balance).equal(0.0));

  // The window budget binds at the window's last stage only.
  const auto stage_cap = param_cap(stage_uid);
  if (!window_last || !stage_cap.has_value()) {
    return true;
  }
  SparseRow cap_row {
      .cost_scale_type = ConstraintScaleType::Energy,
      .class_name = cname,
      .constraint_name = CapName,
      .variable_uid = uid(),
      .context = stg_ctx,
  };
  cap_row[cum] = 1.0;
  if (const auto stage_cap_cost = param_cap_cost(stage_uid)) {
    const auto slack = lp.add_col({
        .lowb = 0.0,
        .cost = *stage_cap_cost
            * CostHelper::cost_factor(scenario.probability_factor(),
                                      stage.discount_factor()),
        .cost_scale_type = ConstraintScaleType::Energy,
        .class_name = cname,
        .variable_name = CapSlackName,
        .variable_uid = uid(),
        .context = stg_ctx,
    });
    cap_row[slack] = -1.0;
    cap_slack_cols_[st_key] = slack;
  }
  cap_rows_[st_key] = lp.add_row(std::move(cap_row).less_equal(*stage_cap));
  return true;
}

bool EmissionZoneLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto pid = id();

  // Per-(scenario, stage) cap streams.  Production / balance streams
  // are gone — the per-source `EmissionSource/*` streams remain the
  // single source of truth for zone-aggregated emissions (post-
  // processors aggregate by zone if needed).
  out.add_row_dual(cname, CapName, pid, cap_rows_);
  if (!cumulative_cols_.empty()) {
    out.add_col_sol(cname, CumulativeName, pid, cumulative_cols_);
    out.add_row_dual(cname, CumulativeName, pid, cumulative_rows_);
  }
  if (!cap_slack_cols_.empty()) {
    out.add_col_sol(cname, CapSlackName, pid, cap_slack_cols_);
    out.add_col_cost(cname, CapSlackName, pid, cap_slack_cols_);
  }

  return true;
}

}  // namespace gtopt
