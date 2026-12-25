/**
 * @file      coal_generator_link_lp.cpp
 * @brief     CoalGeneratorLinkLP — coal draw and grade blend at the burner
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <format>

#include <gtopt/ampl_variable.hpp>
#include <gtopt/coal_generator_link_lp.hpp>
#include <gtopt/coal_grade_lp.hpp>
#include <gtopt/coal_node_lp.hpp>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/fuel_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/system_context.hpp>

namespace gtopt
{

CoalGeneratorLinkLP::CoalGeneratorLinkLP(const CoalGeneratorLink& link,
                                         const InputContext& ic)
    : Base(link, ic, Element::class_name)
{
}

std::vector<SingleId> CoalGeneratorLinkLP::nodes() const
{
  const auto& data = object();
  std::vector<SingleId> out;
  if (!data.blend.empty()) {
    out.reserve(data.blend.size());
    for (const auto& b : data.blend) {
      out.push_back(b.coal_node);
    }
  } else if (data.coal_node) {
    out.push_back(*data.coal_node);
  }
  return out;
}

bool CoalGeneratorLinkLP::add_to_lp(SystemContext& sc,
                                    const ScenarioLP& scenario,
                                    const StageLP& stage,
                                    LinearProblem& lp)
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  static constexpr auto ampl_name = Element::class_name.snake_case();

  const auto& data = object();
  sc.register_ampl_type_metadata(ampl_name, uid(), data.type);
  const auto& gen = sc.element<GeneratorLP>(GeneratorLPSId {data.generator});
  if (!gen.is_active(stage)) {
    return true;
  }
  const auto& gdata = gen.generator();
  const bool scheduled = !gdata.fuel_schedule.empty();

  // Out of service: the link, or every node of its blend, inactive here.
  // Where coal is the unit's fuel it has none: pin it (no free fuel); a
  // unit drawing gas from an active LNG terminal / gas turbine is left
  // to that draw when the link itself is off.
  const bool link_on = is_active(stage);
  const auto node_refs = nodes();
  const bool any_node_on = std::ranges::any_of(
      node_refs,
      [&](const SingleId& sid)
      { return sc.element<CoalNodeLP>(CoalNodeLPSId {sid}).is_active(stage); });
  if (!link_on || (!node_refs.empty() && !any_node_on)) {
    if (!link_on && generator_has_gas_draw(sc, gen, stage)) {
      return true;
    }
    const auto pin_at = fuel_in_use_mask(sc, gdata, stage, Carrier::Coal);
    const auto added = pin_unfuelled_generator(
        sc, gen, scenario, stage, lp, cname, uid(), pin_at);
    if (added > 0 && !pin_warned_) {
      pin_warned_ = true;
      SPDLOG_WARN(
          "CoalGeneratorLink '{}': {} in stage {}: generator '{}' has no "
          "fuel there and is pinned to 0 (no generation, no commitment)",
          data.name,
          link_on ? "every coal node of the link is inactive"
                  : "the link is inactive",
          stage.uid(),
          gdata.name);
    }
    return true;
  }

  // Nodes, their weights (heating value or 1), sulfur and emission
  // factors.  Validation guarantees: 1..max_blend nodes, all graded or
  // one ungraded node, graded nodes with a heating value.
  struct NodeInfo
  {
    const CoalNodeLP* node {nullptr};
    bool active {true};  ///< false: no draw from it (node out of service)
    double weight {1.0};
    double sulfur {0.0};
    double hv {0.0};
    const Array<FuelEmissionFactor>* factors {nullptr};
    /// Per-pollutant fallback of `factors`: the link's `fuel` when the
    /// grade has its own table (a pollutant the grade does not list
    /// keeps the link fuel's factor).
    const Array<FuelEmissionFactor>* fallback {nullptr};
  };
  const Array<FuelEmissionFactor>* link_factors = nullptr;
  if (const auto& f = data.fuel) {
    link_factors = &sc.element<FuelLP>(FuelLPSId {*f}).fuel().emission_factors;
  }
  std::vector<NodeInfo> infos;
  for (const auto& sid : node_refs) {
    const auto& node = sc.element<CoalNodeLP>(CoalNodeLPSId {sid});
    NodeInfo info {
        .node = &node,
        .active = node.is_active(stage),
        .factors = link_factors,
    };
    if (const auto& g = node.coal_node().grade) {
      const auto& grade =
          sc.element<CoalGradeLP>(CoalGradeLPSId {*g}).coal_grade();
      info.hv = grade.heating_value.value_or(0.0);
      info.weight = info.hv;
      info.sulfur = grade.sulfur.value_or(0.0);
      if (!grade.emission_factors.empty()) {
        info.factors = &grade.emission_factors;
        info.fallback = link_factors;
      }
    }
    infos.push_back(info);
  }
  if (infos.empty()) {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = "coal_node",
                .value = "unset",
                .expected = "a coal_node or a non-empty blend",
            });
  }

  const auto& gen_cols = gen.lookup_generation_cols(scenario, stage);
  const auto link_hr = data.heat_rate;
  const auto* noload_cmt = link_noload_commitment(sc, gen, link_hr);
  if (!link_has_fuel_curve(gen, link_hr, noload_cmt)) {
    fail_lp(*this, scenario, stage, link_no_fuel_curve_failure(gen));
  }

  const auto scen_uid = scenario.uid();
  const auto stage_uid = stage.uid();

  BIndexHolder<std::vector<ColIndex>> draws_of;
  BIndexHolder<std::vector<std::pair<ColIndex, double>>> fuel_of;
  BIndexHolder<std::vector<FuelDrawLeg>> elegs_of;
  BIndexHolder<RowIndex> heat_of;
  BIndexHolder<double> active_of;
  const auto fuel_on = scheduled
      ? fuel_in_use_mask(sc, gdata, stage, Carrier::Coal)
      : std::vector<bool> {};
  std::size_t bpos = 0;
  for (const auto& block : stage.blocks()) {
    const auto buid = block.uid();
    if (scheduled) {
      const bool on = fuel_on[bpos];
      active_of[buid] = on ? 1.0 : 0.0;
      fuel_active_param_[{stage_uid, buid}] = on ? 1.0 : 0.0;
      ++bpos;
      if (!on) {
        fuel_of[buid] = {};
        elegs_of[buid] = {};
        continue;
      }
    }

    const auto legs = link_fuel_burn_legs(
        gen, gen_cols, link_hr, noload_cmt, scenario, stage, buid);

    const auto ctx = make_block_context(scen_uid, stage_uid, buid);
    std::vector<ColIndex> draws;
    draws.reserve(infos.size());
    std::vector<std::pair<ColIndex, double>> fuel;
    std::vector<FuelDrawLeg> elegs;
    for (const auto& info : infos) {
      // A blend node out of service has no balance row here: its draw
      // column stays, fixed at 0, so the blend shares keep their
      // positions and the other grades carry the burn.
      const auto col = lp.add_col(SparseCol {
          .uppb = info.active ? LinearProblem::DblMax : 0.0,
          .class_name = cname,
          .variable_name = DrawNames[draws.size()],
          .variable_uid = uid(),
          .context = ctx,
      });
      draws.push_back(col);
      fuel.emplace_back(col, 1.0);
      elegs.push_back({
          .col = col,
          .coef = 1.0,
          .factors = info.factors,
          .fallback = info.fallback,
      });
      if (info.active) {
        const auto& brows = info.node->balance_rows_at(scenario, stage);
        lp.row_at(brows.at(buid))[col] -= 1.0;
      }
    }

    // Heat balance at the burner: Σ w_n draw_n = Σ legs.
    SparseRow heat {
        .class_name = cname,
        .constraint_name = HeatName,
        .variable_uid = uid(),
        .context = ctx,
    };
    for (std::size_t n = 0; n < infos.size(); ++n) {
      heat[draws[n]] = infos[n].weight;
    }
    for (const auto& [col, coef] : legs) {
      if (coef != 0.0) {
        heat[col] -= coef;
      }
    }
    heat_of[buid] = lp.add_row(std::move(heat).equal(0.0));

    // Share limits per blend position.
    for (std::size_t n = 0; n < data.blend.size(); ++n) {
      const auto& share = data.blend[n];
      const auto add_share = [&](std::string_view name, double s, bool lower)
      {
        SparseRow row {
            .class_name = cname,
            .constraint_name = name,
            .variable_uid = uid(),
            .context = ctx,
        };
        for (std::size_t m = 0; m < draws.size(); ++m) {
          row[draws[m]] = (m == n ? 1.0 : 0.0) - s;
        }
        std::ignore = lp.add_row(lower ? std::move(row).greater_equal(0.0)
                                       : std::move(row).less_equal(0.0));
      };
      if (share.min_share) {
        add_share(MinShareName, *share.min_share, true);
      }
      if (share.max_share) {
        add_share(MaxShareName, *share.max_share, false);
      }
    }
    if (const auto smax = data.max_sulfur) {
      SparseRow row {
          .class_name = cname,
          .constraint_name = SulfurName,
          .variable_uid = uid(),
          .context = ctx,
      };
      for (std::size_t n = 0; n < infos.size(); ++n) {
        row[draws[n]] = infos[n].sulfur - *smax;
      }
      std::ignore = lp.add_row(std::move(row).less_equal(0.0));
    }
    if (const auto hmin = data.min_heating_value) {
      SparseRow row {
          .class_name = cname,
          .constraint_name = HeatingValueName,
          .variable_uid = uid(),
          .context = ctx,
      };
      for (std::size_t n = 0; n < infos.size(); ++n) {
        row[draws[n]] = infos[n].hv - *hmin;
      }
      std::ignore = lp.add_row(std::move(row).greater_equal(0.0));
    }

    draws_of[buid] = std::move(draws);
    fuel_of[buid] = std::move(fuel);
    elegs_of[buid] = std::move(elegs);
  }

  const auto st_key = std::tuple {scen_uid, stage_uid};
  draw_cols_[st_key] = std::move(draws_of);
  fuel_legs_[st_key] = std::move(fuel_of);
  emission_legs_[st_key] = std::move(elegs_of);
  heat_rows_[st_key] = std::move(heat_of);
  if (scheduled) {
    fuel_active_[st_key] = std::move(active_of);
  }
  sc.add_ampl_variable(
      ampl_name, uid(), FuelName, scenario, stage, fuel_legs_.at(st_key));
  return true;
}

bool CoalGeneratorLinkLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto pid = id();
  out.add_row_dual(cname, HeatName, pid, heat_rows_);
  if (!out.emit_solution(cname)) {
    return true;
  }
  // Total tonnes per block and the tonnes of each blend position.
  STBIndexHolder<double> fuel;
  std::vector<STBIndexHolder<double>> per_pos(nodes().size());
  for (const auto& [st_key, blocks] : draw_cols_) {
    BIndexHolder<double> vals;
    std::vector<BIndexHolder<double>> pos_vals(per_pos.size());
    for (const auto& [buid, cols] : blocks) {
      double v = 0.0;
      for (std::size_t n = 0; n < cols.size(); ++n) {
        const double x = out.primal(cols[n]);
        v += x;
        pos_vals[n][buid] = x;
      }
      vals[buid] = v;
    }
    fuel[st_key] = std::move(vals);
    for (std::size_t n = 0; n < per_pos.size(); ++n) {
      per_pos[n][st_key] = std::move(pos_vals[n]);
    }
  }
  out.add_col_sol_values(cname, FuelName, pid, fuel);
  if (per_pos.size() > 1) {
    for (std::size_t n = 0; n < per_pos.size() && n < max_blend; ++n) {
      out.add_col_sol_values(cname, DrawNames[n], pid, per_pos[n]);
    }
  }
  if (!fuel_active_.empty()) {
    out.add_col_sol_values(cname, FuelActiveName, pid, fuel_active_);
  }
  return true;
}

}  // namespace gtopt
