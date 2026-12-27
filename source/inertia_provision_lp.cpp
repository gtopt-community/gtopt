/**
 * @file      inertia_provision_lp.cpp
 * @brief     LP formulation for inertia provisions
 * @date      2026-04-13
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements InertiaProvisionLP: creates an r_inertia variable per block
 * and adds a downward coupling constraint:
 *   p - r_inertia >= 0  (generator must produce at least r_inertia)
 *
 * The provision_factor (FE = H*S/Pmin [MWs/MW]) is injected as a
 * coefficient on r_inertia into the InertiaZone requirement row.
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <optional>
#include <ranges>
#include <span>
#include <vector>

#include <gtopt/commitment_lp.hpp>
#include <gtopt/inertia_provision_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reserve_zone_lp.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/system_lp.hpp>

namespace
{

using namespace gtopt;

auto make_izone_indexes(const InputContext& ic,
                        std::span<const SingleId> izones)
{
  // Each `SingleId` in `izones` is resolved directly via
  // `ic.element_index`.
  using IZoneId = ObjectSingleId<InertiaZoneLP>;
  return std::ranges::to<std::vector>(
      izones
      | std::views::transform([&](const SingleId& iz)
                              { return ic.element_index(IZoneId {iz}); }));
}

}  // namespace

namespace gtopt
{

InertiaProvisionLP::InertiaProvisionLP(const InertiaProvision& ip,
                                       const InputContext& ic)
    : Base(ip, ic, Element::class_name)
    , generator_index_(ic.element_index(generator_sid()))
    , inertia_zone_indexes_(
          make_izone_indexes(ic, inertia_provision().inertia_zones))
    , provision_max_(ic,
                     Element::class_name,
                     id(),
                     std::move(inertia_provision().provision_max))
    , provision_factor_(ic,
                        Element::class_name,
                        id(),
                        std::move(inertia_provision().provision_factor))
    , cost_(ic, Element::class_name, id(), std::move(inertia_provision().cost))
{
}

bool InertiaProvisionLP::add_to_lp(const SystemContext& sc,
                                   const ScenarioLP& scenario,
                                   const StageLP& stage,
                                   LinearProblem& lp)
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  static constexpr auto ampl_name = Element::class_name.snake_case();

  if (!is_active(stage)) {
    return true;
  }

  auto&& generator_lp = sc.element(generator_index_);
  if (!generator_lp.is_active(stage)) {
    return true;
  }

  // No try/catch: any failure propagates to the add_to_lp driver, which
  // reports it with the element context (lp_build_error.hpp).
  {
    // Tolerant lookup (mirrors reserve_provision_lp / emission_source_lp):
    // when every block was elided by the P1 zero-pmax optimization the
    // outer key is absent.  ``generation_cols_at`` would throw; the
    // empty map returned here makes the per-block ``find`` below iterate
    // zero times so no inertia constraint is emitted for an OFF unit.
    auto&& generation_cols =
        generator_lp.lookup_generation_cols(scenario, stage);
    const auto& blocks = stage.blocks();

    // `provision_factor_` / `cost_` are now per-(stage, block); the
    // legacy per-stage `stage_pf` short-circuit is replaced by a
    // per-block resolution inside the loop.
    const auto& ip = inertia_provision();

    const auto st_key = std::tuple {scenario.uid(), stage.uid()};
    // Reserve zones whose plane-based requirement uses one of this
    // provision's inertia zones: their inertia definition row
    // `I − Σ pf·r = 0` receives `−pf` (ReserveZoneLP runs first and has
    // already resolved its inertia-zone reference).
    std::vector<const ReserveZoneLP*> plane_zones;
    for (const auto& rz : sc.elements<ReserveZoneLP>()) {
      const auto& rz_iz = rz.inertia_zone_index();
      if (rz_iz && std::ranges::contains(inertia_zone_indexes_, *rz_iz)) {
        plane_zones.push_back(&rz);
      }
    }

    // Commitment of this unit (nullptr when none): its
    // status feeds the `"commitment"` / `"exogenous"` plane inertia
    // terms, its committed minimum the default provision factor / cap.
    const auto* const commitment =
        find_unit_commitment(sc, generator_index_, stage);

    BIndexHolder<ColIndex> pcols;
    BIndexHolder<RowIndex> crows;
    map_reserve(pcols, blocks.size());
    map_reserve(crows, blocks.size());
    bool lacks_consumer = false;

    for (const auto& block : blocks) {
      const auto buid = block.uid();

      const auto gcol_it = generation_cols.find(buid);
      if (gcol_it == generation_cols.end()) {
        // The unit is active at 0 MW (`lp_reduction`): no inertia.
        if (sc.options().lp_reduction()) {
          add_zero_cell(zero_cells_, scenario, stage, buid);
        }
        continue;
      }
      const auto gcol = gcol_it->second;

      // Pmin is the committed minimum stable output (max of
      // Generator.pmin and Commitment.pmin), from the input parameters:
      // the generation column's lowb is 0 under the documented UC
      // pattern (Generator.pmin = 0 + Commitment.pmin), which made both
      // defaults below fall back to Pmax.
      const auto gen_pmin =
          committed_pmin(commitment, generator_lp, stage.uid(), buid);
      const auto gen_pmax = lp.get_col_uppb(gcol);
      const auto inf_lim = std::min(lp.infinity(), LinearProblem::DblMax);

      // Resolve provision_factor for this block.  Per-(stage, block)
      // schedule wins; fallback chain is H × S / Pmin → 1.0, with H and
      // S the effective values (a provision field, else the Generator's
      // — see effective_inertia).
      const auto eff = effective_inertia(ip, generator_lp.generator());
      const auto block_pf = provision_factor_.optval(stage.uid(), buid);
      double pf_value = 1.0;
      if (block_pf) {
        pf_value = block_pf.value();
      } else if (eff.inertia_constant && eff.rated_power) {
        const auto pmin_eff =
            (gen_pmin > 0.0) ? gen_pmin : gen_pmax;  // fallback
        // H·S / Pmax with an unbounded generator (the DblMax / solver-
        // infinity column bound) is ~1e-306: a coefficient that the
        // eps filter drops, silently zeroing the unit's inertia.
        if (!std::isfinite(pmin_eff) || is_infinity(pmin_eff, inf_lim)) {
          fail_lp(*this,
                  scenario,
                  stage,
                  {
                      .field = "provision_factor",
                      .value = "unset",
                      .expected = "provision_factor, or a finite unit "
                                  "Pmin / Pmax for H·S / Pmin",
                      .detail = std::format(
                          "generator '{}' has no pmin and no finite upper "
                          "bound in block {}, so H·S / Pmin has no finite "
                          "divisor",
                          generator_lp.generator().name,
                          buid),
                      .block = buid,
                  });
        }
        if (pmin_eff > 0.0) {
          pf_value =
              eff.inertia_constant.value() * eff.rated_power.value() / pmin_eff;
        }
      }

      if (pf_value <= 0.0) {
        continue;
      }

      // Resolve provision_max: schedule > committed Pmin > gen_pmax
      const auto block_pmax =
          provision_max_.optval(stage.uid(), buid)
              .value_or(gen_pmin > 0.0 ? gen_pmin : gen_pmax);

      // LP-size: a zero provision ceiling fixes ``r_inertia`` at 0 — the
      // coupling row ``p − r_inertia ≥ 0`` reduces to ``p ≥ 0`` (already
      // implied by the generation column's lower bound) and the
      // ``pf · r_inertia`` term injected into every zone requirement row
      // is identically 0.  Skip the fixed-zero column, the coupling row,
      // and the zone-coefficient stamps.  Write-out rule: the
      // provision is written as 0.
      if (sc.options().lp_reduction() && block_pmax <= 0.0) {
        add_zero_cell(zero_cells_, scenario, stage, buid);
        continue;
      }

      const auto block_cost = cost_.optval(stage.uid(), buid).value_or(0.0);

      // The provision column needs a consumer in this block: an active
      // inertia zone's requirement row, or a plane reserve zone's
      // endogenous inertia row.  When the provision names zones but all
      // of them are out of service (or have no row in the block), the
      // column would only be capped by `p` — a dangling variable whose
      // (possibly negative) cost earns a phantom objective credit — so it
      // is not built (as ReserveProvisionLP skips a provision with no
      // zone row).  A provision that names no zone at all keeps its
      // column (user constraints may consume it).
      const auto izone_row = [&](const auto& izone_index)
      {
        auto&& izone = sc.element(izone_index);
        if (!izone.is_active(stage)) {
          return std::optional<RowIndex> {};
        }
        const auto& req_rows = izone.requirement_rows();
        const auto rit = req_rows.find(st_key);
        if (rit == req_rows.end()) {
          return std::optional<RowIndex> {};
        }
        const auto bit = rit->second.find(buid);
        return bit == rit->second.end() ? std::optional<RowIndex> {}
                                        : std::optional {bit->second};
      };
      const bool endogenous_plane = std::ranges::any_of(
          plane_zones,
          [&](const ReserveZoneLP* rz)
          {
            return rz->inertia_term() == ReserveZoneLP::InertiaTerm::endogenous
                && rz->lookup_inertia_row(scenario, stage, buid).has_value();
          });
      const bool names_zones =
          !inertia_zone_indexes_.empty() || !plane_zones.empty();
      const bool has_consumer = !names_zones || endogenous_plane
          || std::ranges::any_of(inertia_zone_indexes_,
                                 [&](const auto& iz)
                                 { return izone_row(iz).has_value(); });

      std::optional<ColIndex> pcol_opt;
      if (has_consumer) {
        // Create provision variable r_inertia
        const auto pcol = lp.add_col({
            .uppb = block_pmax,
            .cost = CostHelper::block_ecost(scenario, stage, block, block_cost),
            .class_name = cname,
            .variable_name = ProvisionName,
            .variable_uid = uid(),
            .context =
                make_block_context(scenario.uid(), stage.uid(), block.uid()),
        });
        pcols[buid] = pcol;

        // Downward coupling: p - r_inertia >= 0
        auto crow =
            SparseRow {
                .class_name = cname,
                .constraint_name = CouplingName,
                .variable_uid = uid(),
                .context = make_block_context(
                    scenario.uid(), stage.uid(), block.uid()),
            }
                .greater_equal(0.0);
        crow[gcol] = 1.0;
        crow[pcol] = -1.0;
        crows[buid] = lp.add_row(std::move(crow));

        // Inject provision_factor * r_inertia into each zone's requirement row
        for (auto&& izone_index : inertia_zone_indexes_) {
          if (const auto req_row = izone_row(izone_index)) {
            lp.set_coeff(*req_row, pcol, pf_value);
          }
        }
        pcol_opt = pcol;
      } else {
        if (std::ranges::any_of(
                inertia_zone_indexes_,
                [&](const auto& iz)
                { return sc.element(iz).has_zero_row(scenario, stage, buid); }))
        {
          // Zones with a requirement of 0 and no row (`lp_reduction`).
          add_zero_cell(zero_cells_, scenario, stage, buid);
        }
        lacks_consumer = true;
      }

      // CPF plane inertia term (ReserveZoneLP::inertia_term):
      //  endogenous  I −= pf·r            (dispatch-based, PLEXOS-compat)
      //  commitment  I −= I_c·u           (status), or K += I_c when the
      //              unit has no status column but is forced on (pmin > 0)
      //  exogenous   K += I_c for must-run units only (status pinned on,
      //              or uncommitted with pmin > 0) — pure data
      // I_c = pf · provision_max = H·S when on, capped by the unit's own
      // pmax: a loose provision_max (harmless in the endogenous form, where
      // r ≤ p ≤ pmax) must not inflate the status-based inertia.
      const bool finite_pmax = gen_pmax > 0.0 && gen_pmax < 1e19
          && !is_infinity(gen_pmax, lp.infinity());
      const double unit_inertia = pf_value
          * (finite_pmax ? std::min(block_pmax, gen_pmax) : block_pmax);
      // I_c enters the plane rows as a coefficient (−I_c·u) or a fixed
      // bound (K += I_c): it must be finite there.
      const auto require_finite_unit_inertia = [&]
      {
        if (std::isfinite(unit_inertia) && !is_infinity(unit_inertia, inf_lim))
        {
          return;
        }
        fail_lp(*this,
                scenario,
                stage,
                {
                    .field = "provision_max",
                    .value = "unbounded",
                    .expected = "provision_max, or a finite unit Pmin / Pmax",
                    .detail = std::format(
                        "the status-based inertia I_c = pf·provision_max of "
                        "generator '{}' is not finite in block {}",
                        generator_lp.generator().name,
                        buid),
                    .block = buid,
                });
      };
      // Without a status column the unit is forced on only by a hard
      // always-on floor, i.e. the generation column's own lower bound.
      const auto ucol = commitment != nullptr
          ? commitment->lookup_status_col(scenario, stage, buid)
          : std::nullopt;
      const bool forced_on = ucol ? lp.get_col_lowb(*ucol) >= 1.0 - 1e-9
                                  : lp.get_col_lowb(gcol) > 0.0;
      for (const auto* rz : plane_zones) {
        const auto irow = rz->lookup_inertia_row(scenario, stage, buid);
        if (!irow) {
          continue;
        }
        const auto kcol = rz->lookup_inertia_fixed_col(scenario, stage, buid);
        const auto raise_fixed = [&]
        {
          if (kcol) {
            require_finite_unit_inertia();
            const double k = lp.get_col_uppb(*kcol) + unit_inertia;
            lp.set_col_lowb(*kcol, k);
            lp.set_col_uppb(*kcol, k);
          }
        };
        switch (rz->inertia_term()) {
          case ReserveZoneLP::InertiaTerm::endogenous:
            if (pcol_opt) {
              lp.set_coeff(*irow, *pcol_opt, -pf_value);
            }
            break;
          case ReserveZoneLP::InertiaTerm::commitment:
            if (ucol) {
              require_finite_unit_inertia();
              lp.set_coeff(*irow, *ucol, -unit_inertia);
            } else if (forced_on) {
              raise_fixed();
            }
            break;
          case ReserveZoneLP::InertiaTerm::exogenous:
            if (forced_on) {
              raise_fixed();
            }
            break;
        }
      }
    }

    // Store index holders
    if (!pcols.empty() || !lacks_consumer) {
      provision_cols_[st_key] = std::move(pcols);
    }
    if (!crows.empty()) {
      coupling_rows_[st_key] = std::move(crows);
    }

    // Register PAMPL-visible provision columns
    if (const auto it = provision_cols_.find(st_key);
        it != provision_cols_.end() && !it->second.empty())
    {
      sc.add_ampl_variable(
          ampl_name, uid(), ProvName, scenario, stage, it->second);
    }
  }

  return true;
}

bool InertiaProvisionLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto pid = id();

  out.add_col_sol(cname, ProvisionName, pid, provision_cols_);
  out.add_col_sol_zeros(cname, ProvisionName, pid, zero_cells_);
  out.add_col_cost(cname, ProvisionName, pid, provision_cols_);
  out.add_row_dual(cname, CouplingName, pid, coupling_rows_);

  return true;
}

}  // namespace gtopt
