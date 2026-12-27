/**
 * @file      reserve_output_range.cpp
 * @brief     Output range of a reserve provision (`output_min`,
 *            `output_max`)
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A unit gives a reserve only while its output is inside a range [lo, hi]
 * (the AGC band).  One selector z per unit, block and range:
 *
 *   z <= u                                            (range_status)
 *   p + sum r_up <= Pmax*u - (Pmax - hi)*z            (range_upper)
 *   p - sum r_dn >= Pmin*u + (lo - Pmin)*z            (range_lower)
 *   r_up <= R*z,  r_dn <= R*z                         (range_*_provision)
 *
 * with R = min(rmax, hi - lo).  z = 1 puts the output and the output with
 * the reserve in [lo, hi]; z = 0 leaves the unit's own limits and no
 * reserve.  The limits of the unit are the big-M values.  Without a status
 * u the unit's limits are constants.
 *
 * z is binary only on a chronological stage of a monolithic run.  Anywhere
 * else it is continuous in [0, 1].  This is exact in the mean for a load
 * block: when every hour of the block satisfies the rows, so do the means
 * of p, r, u and z, and z is the share of the hours in the range.  It is
 * also a convex outer model, so SDDP cuts stay valid.
 *
 * The rows are added after all the elements (see `SystemLP`), because the
 * status columns are built after the reserve provisions.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/commitment_lp.hpp>
#include <gtopt/converter_lp.hpp>
#include <gtopt/integer_variable.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/pricing_mode.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

namespace
{

/// Two power values closer than this are the same limit [MW].
constexpr double output_range_tol = 1e-9;

/// Why z is continuous on a stage; each reason is logged once per run.
enum class RangeRelax : std::uint8_t
{
  decomposition = 0,
  load_blocks,
  continuous_phase,
  relaxed_commitment,
  no_commitment,
  count_,
};

constexpr std::array<std::string_view,
                     static_cast<std::size_t>(RangeRelax::count_)>
    range_relax_text {
        "method sddp / cascade",
        "stage of load blocks",
        "continuous phase or --no-mip",
        "relaxed commitment",
        "commitment left out (skip_commitment)",
    };

/// The commitment that gives the status column of a generator, and the
/// element that owns the integer status (the configuration of a member).
struct OutputRangeStatus
{
  const CommitmentLP* status {nullptr};
  const CommitmentLP* owner {nullptr};
};

[[nodiscard]] OutputRangeStatus output_range_status(
    const SystemContext& sc,
    ElementIndex<GeneratorLP> generator,
    const StageLP& stage)
{
  const auto* const uc = find_unit_commitment(sc, generator, stage);
  if (uc == nullptr || !uc->is_member()) {
    return {
        .status = uc,
        .owner = uc,
    };
  }
  const auto& all = sc.elements<CommitmentLP>();
  const auto it = std::ranges::find_if(
      all,
      [&](const auto& c) { return uc->commitment().configuration == c.uid(); });
  return {
      .status = uc,
      .owner = it != all.end() ? &*it : uc,
  };
}

[[nodiscard]] std::optional<RangeRelax> output_range_relax(
    const SystemContext& sc, const StageLP& stage, const CommitmentLP* owner)
{
  const auto method = sc.options().method_type_enum();
  if (method == MethodType::sddp || method == MethodType::cascade) {
    return RangeRelax::decomposition;
  }
  if (!stage.is_chronological()) {
    return RangeRelax::load_blocks;
  }
  if (sc.simulation().phase_is_continuous(stage)) {
    return RangeRelax::continuous_phase;
  }
  if (sc.options().model_options().skip_commitment.value_or(
          DefaultRef<Bool> {"model", "skip-commitment"}))
  {
    return RangeRelax::no_commitment;
  }
  if (owner != nullptr && owner->commitment().relax.value_or(false)) {
    return RangeRelax::relaxed_commitment;
  }
  return std::nullopt;
}

void log_output_range_relax(const ReserveProvisionLP& rprov,
                            const StageLP& stage,
                            RangeRelax why)
{
  static std::array<std::atomic<bool>,
                    static_cast<std::size_t>(RangeRelax::count_)>
      logged {};
  const auto pos = static_cast<std::size_t>(why);
  if (!logged.at(pos).exchange(true, std::memory_order_relaxed)) {
    SPDLOG_INFO(
        "ReserveProvision '{}': output_min / output_max have no binary on "
        "stage {} ({}).  The unit may give the reserve for a share of the "
        "block, from 0 to 1.  Logged once per run for this reason.",
        rprov.object().name,
        stage.uid(),
        range_relax_text.at(pos));
  }
}

void log_output_range_unreachable(const ReserveProvisionLP& rprov,
                                  const StageLP& stage,
                                  BlockUid buid)
{
  static std::atomic<bool> logged {false};
  if (!logged.exchange(true, std::memory_order_relaxed)) {
    SPDLOG_INFO(
        "ReserveProvision '{}': the unit cannot reach output_min / output_max "
        "at stage {} block {} (derated?), so it gives no reserve there.  "
        "Logged once per run.",
        rprov.object().name,
        stage.uid(),
        buid);
  }
}

/// An empty row of one provision and block.
[[nodiscard]] SparseRow output_range_row(std::string_view name,
                                         Uid uid,
                                         const ScenarioLP& scenario,
                                         const StageLP& stage,
                                         BlockUid buid)
{
  return SparseRow {
      .class_name = ReserveProvisionLP::Element::class_name,
      .constraint_name = name,
      .variable_uid = uid,
      .context = make_block_context(scenario.uid(), stage.uid(), buid),
  };
}

void set_nonzero(SparseRow& row, ColIndex col, double coef)
{
  if (std::abs(coef) > output_range_tol) {
    row[col] = coef;
  }
}

[[nodiscard]] bool is_finite_limit(double v, const LinearProblem& lp)
{
  return std::isfinite(v) && std::abs(v) < 1e19
      && !is_infinity(v, lp.infinity());
}

}  // namespace

void ReserveProvisionLP::add_output_range_block(
    std::span<ReserveProvisionLP* const> members,
    const RangeUnit& unit,
    std::pair<double, double> range,
    SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    BlockUid buid,
    LinearProblem& lp)
{
  const auto [lo, hi] = range;
  auto& first = *members.front();
  const auto st = std::tuple {scenario.uid(), stage.uid()};

  // A derated unit may not reach the range in this block: no reserve.
  const bool reachable =
      lo <= unit.pmax + output_range_tol && hi >= unit.pmin - output_range_tol;
  if (!reachable) {
    log_output_range_unreachable(first, stage, buid);
  }
  const std::array<BlockUid, 1> blk {buid};
  const auto zcol = sc.add_integer_col(
      lp,
      IntegerVariable::key(scenario,
                           stage,
                           Element::class_name,
                           first.uid(),
                           InRangeName,
                           IntegerScope::Block,
                           buid),
      SparseCol {
          .lowb = 0.0,
          .uppb = reachable ? 1.0 : 0.0,
          .pin_scale = true,
          .class_name = Element::class_name,
          .variable_name = InRangeName,
          .variable_uid = first.uid(),
          .context = make_block_context(scenario.uid(), stage.uid(), buid),
      },
      unit.integer ? IntegerDomain::Binary : IntegerDomain::Relaxed,
      IntegerScope::Block,
      buid,
      std::span<const BlockUid> {blk});
  if (unit.integer && unit.fast_start) {
    lp.add_fast_start_cols(std::array {zcol});
  }

  if (unit.ucol) {
    auto row =
        output_range_row(RangeStatusName, first.uid(), scenario, stage, buid)
            .less_equal(0.0);
    row[zcol] = 1.0;
    row[*unit.ucol] = -1.0;
    std::ignore = lp.add_row(std::move(row));
  }

  // Limits of p with the reserve of the provisions in `with` (all of one
  // shared headroom, or one provision, or none).
  const auto add_limit =
      [&](bool upper, std::span<ReserveProvisionLP* const> with)
  {
    auto& owner = with.empty() ? first : *with.front();
    const double limit = upper ? unit.pmax : unit.pmin;
    const double shift = upper ? hi - unit.pmax : lo - unit.pmin;
    const double constant = unit.gated ? 0.0 : limit;
    auto row = output_range_row(upper ? RangeUpperName : RangeLowerName,
                                owner.uid(),
                                scenario,
                                stage,
                                buid);
    if (upper) {
      row.less_equal(constant);
    } else {
      row.greater_equal(constant);
    }
    row[unit.gcol] = 1.0;
    for (const auto* rp : with) {
      const auto rcol = upper
          ? rp->lookup_up_provision_col(scenario, stage, buid)
          : rp->lookup_dn_provision_col(scenario, stage, buid);
      if (rcol) {
        row[*rcol] = upper ? 1.0 : -1.0;
      }
    }
    if (unit.gated && unit.ucol) {
      set_nonzero(row, *unit.ucol, -limit);
    }
    set_nonzero(row, zcol, -shift);
    auto& rows = upper ? owner.range_upper_rows_ : owner.range_lower_rows_;
    rows[st][buid] = lp.add_row(std::move(row));
  };
  const auto add_side = [&](bool upper)
  {
    std::vector<ReserveProvisionLP*> shared;
    bool any = false;
    for (auto* rp : members) {
      const auto rcol = upper
          ? rp->lookup_up_provision_col(scenario, stage, buid)
          : rp->lookup_dn_provision_col(scenario, stage, buid);
      if (!rcol) {
        continue;
      }
      any = true;
      if (rp->shared_headroom()) {
        shared.push_back(rp);
      } else {
        add_limit(upper, std::array {rp});
      }
    }
    if (!shared.empty() || !any) {
      add_limit(upper, shared);
    }
  };
  if (hi < unit.pmax - output_range_tol) {
    add_side(true);
  }
  if (lo > unit.pmin + output_range_tol) {
    add_side(false);
  }

  // The reserve itself: 0 outside the range, at most the width of the
  // range inside it.
  const double width =
      std::max(0.0, std::min(hi, unit.pmax) - std::max(lo, unit.pmin));
  for (auto* rp : members) {
    rp->in_range_cols_[st][buid] = zcol;
    for (const bool upward : {true, false}) {
      const auto rcol = upward
          ? rp->lookup_up_provision_col(scenario, stage, buid)
          : rp->lookup_dn_provision_col(scenario, stage, buid);
      if (!rcol) {
        continue;
      }
      auto row =
          output_range_row(upward ? RangeUpProvisionName : RangeDnProvisionName,
                           rp->uid(),
                           scenario,
                           stage,
                           buid)
              .less_equal(0.0);
      row[*rcol] = 1.0;
      set_nonzero(row, zcol, -std::min(width, lp.get_col_uppb(*rcol)));
      std::ignore = lp.add_row(std::move(row));

      // `urmin` / `drmin` hold only in the range.  With a status the floor
      // is already the row r - rmin*u >= 0: z replaces u.
      const auto& dir = upward ? rp->up : rp->dp;
      if (const auto frow =
              lookup_inner(dir.min_provision_rows, scenario, stage, buid);
          frow && unit.ucol)
      {
        const double rmin = -lp.get_coeff(*frow, *unit.ucol);
        lp.set_coeff(*frow, *unit.ucol, 0.0);
        lp.set_coeff(*frow, zcol, -rmin);
      } else if (const double rmin = lp.get_col_lowb(*rcol); rmin > 0.0) {
        auto floor_row =
            output_range_row(upward ? MinUpProvisionName : MinDnProvisionName,
                             rp->uid(),
                             scenario,
                             stage,
                             buid)
                .greater_equal(0.0);
        floor_row[*rcol] = 1.0;
        floor_row[zcol] = -rmin;
        std::ignore = lp.add_row(std::move(floor_row));
        lp.set_col_lowb(*rcol, 0.0);
      }
    }
  }
}

void ReserveProvisionLP::add_output_ranges(
    std::span<ReserveProvisionLP> provisions,
    SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp)
{
  // The provisions with a range, one list per unit, in element order.
  std::vector<std::vector<ReserveProvisionLP*>> units;
  for (auto& rp : provisions) {
    if (!rp.has_output_range() || !rp.is_active(stage) || !rp.has_generator()
        || rp.has_demand())
    {
      continue;
    }
    const auto it = std::ranges::find_if(
        units,
        [&](const auto& u)
        { return u.front()->generator_index == rp.generator_index; });
    if (it == units.end()) {
      units.push_back({&rp});
    } else {
      it->push_back(&rp);
    }
  }

  struct Group
  {
    double lo;
    double hi;
    std::vector<ReserveProvisionLP*> members;
  };

  for (const auto& unit_provisions : units) {
    const auto& front = *unit_provisions.front();
    const auto& gen = sc.element(front.generator_index);
    if (!gen.is_active(stage)) {
      continue;
    }
    if (is_native_bess_reserve_generator(sc, gen)) {
      fail_lp(front,
              scenario,
              stage,
              {
                  .field = "output_min",
                  .expected = "a generator, not the discharge of a battery "
                              "with reserve_sustain_hours",
              });
    }
    const auto [uc, owner] =
        output_range_status(sc, front.generator_index, stage);
    const auto relax = output_range_relax(sc, stage, owner);
    const bool fast_start = owner != nullptr
        && is_fast_start(owner->commitment().fast_start,
                         owner->commitment().min_up_time,
                         owner->commitment().min_down_time,
                         sc.options().fast_start_max_hours());
    // Power-based rows: the block output is a mean over a start or stop
    // too, positive with u = 0, so u does not multiply its limits.
    const bool power_based = owner != nullptr
        && owner->commitment().is_power_based(sc.options().uc_power_based());

    for (const auto& block : stage.blocks()) {
      const auto buid = block.uid();
      const auto gcol = gen.lookup_generation_col(scenario, stage, buid);
      if (!gcol) {
        continue;
      }
      const auto ucol = uc != nullptr
          ? uc->lookup_status_col(scenario, stage, buid)
          : std::nullopt;
      const double pmax = lp.get_col_uppb(*gcol);
      const double always_pmin = lp.get_col_lowb(*gcol);
      double pmin = always_pmin;
      if (ucol) {
        // Of a member: its own pmin.  The pmin of the configuration is a
        // limit of the sum of the members.
        pmin = std::max(pmin,
                        uc->committed_pmin(stage.uid(), buid).value_or(pmin));
      }

      std::vector<Group> groups;
      for (auto* rp : unit_provisions) {
        if (!rp->lookup_up_provision_col(scenario, stage, buid)
            && !rp->lookup_dn_provision_col(scenario, stage, buid))
        {
          continue;  // no reserve offered in this block
        }
        const auto min_v = rp->output_min_.optval(stage.uid(), buid);
        const auto max_v = rp->output_max_.optval(stage.uid(), buid);
        if (min_v && max_v && *min_v > *max_v + output_range_tol) {
          fail_lp(*rp,
                  scenario,
                  stage,
                  {
                      .field = "output_min",
                      .value = std::format("{}", *min_v),
                      .expected = "output_min <= output_max",
                      .detail = std::format("output_max = {}", *max_v),
                      .block = buid,
                  });
        }
        const double lo = std::max(min_v.value_or(pmin), pmin);
        const double hi = std::min(max_v.value_or(pmax), pmax);
        // The range covers the whole operation of the unit: nothing to add.
        if (lo <= pmin + output_range_tol && hi >= pmax - output_range_tol) {
          continue;
        }
        if (!is_finite_limit(pmax, lp) || !is_finite_limit(always_pmin, lp)) {
          fail_lp(*rp,
                  scenario,
                  stage,
                  {
                      .field = "output_min",
                      .value = std::format("pmax = {}", pmax),
                      .expected = "a generator with finite pmin and pmax",
                      .block = buid,
                  });
        }
        const auto it = std::ranges::find_if(
            groups,
            [&](const Group& g)
            {
              return std::abs(g.lo - lo) <= output_range_tol
                  && std::abs(g.hi - hi) <= output_range_tol;
            });
        if (it == groups.end()) {
          groups.push_back({
              .lo = lo,
              .hi = hi,
              .members = {rp},
          });
        } else {
          it->members.push_back(rp);
        }
      }
      if (groups.empty()) {
        continue;
      }
      if (relax) {
        log_output_range_relax(front, stage, *relax);
      }
      const RangeUnit unit {
          .gcol = *gcol,
          .ucol = ucol,
          .pmin = power_based ? always_pmin : pmin,
          .pmax = pmax,
          .gated = ucol.has_value() && !power_based,
          .integer = !relax.has_value(),
          .fast_start = fast_start,
      };
      for (const auto& g : groups) {
        add_output_range_block(
            g.members, unit, {g.lo, g.hi}, sc, scenario, stage, buid, lp);
      }
    }
  }
}

}  // namespace gtopt
