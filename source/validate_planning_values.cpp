// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      validate_planning_values.cpp
 * @brief     Value checks of the input data, tables included
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/battery_flow_mode.hpp>
#include <gtopt/fuel.hpp>
#include <gtopt/line_losses.hpp>
#include <gtopt/lng_terminal.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/validation/input_values.hpp>

namespace gtopt
{

namespace
{

using input_sched::Extrema;
using input_sched::Resolver;

/// Slack for values rounded in the input files.
constexpr double kValueTol = 1.0e-6;

/// Same rule as the other load-time checks: a field with one value 0.
[[nodiscard]] bool value_inactive(const OptActive& active) noexcept
{
  if (!active) {
    return false;
  }
  const auto* flag = std::get_if<Int>(&*active);
  return flag != nullptr && *flag == 0;
}

/// The field is given by an input table.
template<typename Field>
[[nodiscard]] bool from_table(const Field& fs)
{
  return std::holds_alternative<FileSched>(fs);
}
template<typename Field>
[[nodiscard]] bool from_table(const std::optional<Field>& fs)
{
  return fs && from_table(*fs);
}

/// Class whose folder holds the tables of a profile.
template<typename Profile>
[[nodiscard]] constexpr std::string_view table_class(
    const Profile& /*profile*/) noexcept
{
  return Profile::class_name.full_name();
}
/// The tables of a `CapacityProfile` are in the folder of the profile class
/// of its owner (as `CapacityProfileLP` reads them).
[[nodiscard]] constexpr std::string_view table_class(
    const CapacityProfile& profile) noexcept
{
  return profile.owner_kind == ProfileOwnerKind::Demand
      ? DemandProfile::class_name.full_name()
      : GeneratorProfile::class_name.full_name();
}

/// Offenders of one rule: the count and the worst names.
class ValueOffenders
{
public:
  void add(double score, std::string text)
  {
    m_items_.emplace_back(score, std::move(text));
  }

  [[nodiscard]] std::size_t count() const noexcept { return m_items_.size(); }

  /// "a; b; c (+N more)", highest score first.
  [[nodiscard]] std::string top() const
  {
    constexpr std::size_t max_named = 3;
    auto items = m_items_;
    std::ranges::stable_sort(
        items, [](const auto& a, const auto& b) { return a.first > b.first; });
    const auto shown = std::min(items.size(), max_named);
    std::string out;
    for (std::size_t i = 0; i < shown; ++i) {
      out += (i == 0 ? "" : "; ") + items[i].second;
    }
    if (items.size() > shown) {
      out += std::format(" (+{} more)", items.size() - shown);
    }
    return out;
  }

private:
  std::vector<std::pair<double, std::string>> m_items_ {};
};

/// Elements of one class by uid or name.
template<typename Element>
class ValueIndex
{
public:
  explicit ValueIndex(const std::vector<Element>& elements)
  {
    for (const auto& e : elements) {
      m_by_uid_.emplace(e.uid, &e);
      m_by_name_.emplace(std::string_view {e.name}, &e);
    }
  }

  [[nodiscard]] const Element* find(const SingleId& sid) const
  {
    if (const auto* u = std::get_if<Uid>(&sid)) {
      const auto it = m_by_uid_.find(*u);
      return it == m_by_uid_.end() ? nullptr : it->second;
    }
    const auto it = m_by_name_.find(std::string_view {std::get<Name>(sid)});
    return it == m_by_name_.end() ? nullptr : it->second;
  }

private:
  std::unordered_map<Uid, const Element*> m_by_uid_ {};
  std::unordered_map<std::string_view, const Element*> m_by_name_ {};
};

/// Lowest power price [$/MWh] that the input itself can set.
struct NegativeSource
{
  double price {0.0};
  std::string label {};
  std::size_t count {0};

  void add(double p, std::string text)
  {
    if (p >= -kValueTol) {
      return;
    }
    ++count;
    if (p < price) {
      price = p;
      label = std::move(text);
    }
  }
};

class ValueChecker
{
public:
  ValueChecker(ValidationResult& result,
               const Planning& planning,
               Resolver& res)
      : m_result_(&result)
      , m_planning_(&planning)
      , m_system_(&planning.system)
      , m_res_(&res)
  {
  }

  void run()
  {
    check_fractions();
    if (!m_planning_->options.sanity_options.effective_enable()) {
      return;
    }
    check_costs();
    check_lines();
    check_table_values();
    check_price_source();
    log_unread_fields();
  }

private:
  ValidationResult* m_result_;
  const Planning* m_planning_;
  const System* m_system_;
  Resolver* m_res_;

  template<typename Field>
  [[nodiscard]] std::optional<Extrema> ext(std::string_view cls,
                                           Uid uid,
                                           const Field& fs)
  {
    return m_res_->extrema(cls, uid, fs);
  }

  void warn(const ValueOffenders& off,
            std::string_view what,
            std::string_view note)
  {
    if (off.count() > 0) {
      m_result_->warnings.push_back(std::format(
          "Input check: {} {}: {}{}", off.count(), what, off.top(), note));
    }
  }

  void check_fractions()
  {
    ValueOffenders eff;
    for (const auto& bat : m_system_->battery_array) {
      if (value_inactive(bat.active)) {
        continue;
      }
      const auto probe = [&](std::string_view field, const auto& fs)
      {
        const auto e = ext(Battery::class_name.full_name(), bat.uid, fs);
        if (e && (e->max > 1.0 + kValueTol || e->min < -kValueTol)) {
          const double v = e->max > 1.0 + kValueTol ? e->max : e->min;
          eff.add(std::abs(v),
                  std::format("Battery '{}' {} = {:g}", bat.name, field, v));
        }
      };
      probe("input_efficiency", bat.input_efficiency);
      probe("output_efficiency", bat.output_efficiency);
    }
    ValueOffenders loss;
    const auto probe_loss = [&](const auto& array)
    {
      for (const auto& e : array) {
        if (value_inactive(e.active)) {
          continue;
        }
        const auto cls = e.class_name.full_name();
        const auto x = ext(cls, e.uid, e.lossfactor);
        if (x && (x->max >= 1.0 || x->min < -kValueTol)) {
          const double v = x->max >= 1.0 ? x->max : x->min;
          loss.add(std::abs(v),
                   std::format("{} '{}' lossfactor = {:g}", cls, e.name, v));
        }
      }
    };
    probe_loss(m_system_->line_array);
    probe_loss(m_system_->generator_array);
    probe_loss(m_system_->demand_array);

    if (eff.count() > 0) {
      m_result_->errors.push_back(std::format(
          "Input check: {} battery efficiency value(s) outside [0, 1] p.u. "
          "(a fraction, not a percentage; above 1 the battery creates "
          "energy): {}",
          eff.count(),
          eff.top()));
    }
    if (loss.count() > 0) {
      m_result_->errors.push_back(std::format(
          "Input check: {} loss factor(s) outside [0, 1) p.u. (a fraction, "
          "not a percentage): {}",
          loss.count(),
          loss.top()));
    }
  }

  void check_costs()
  {
    ValueOffenders off;
    const auto probe = [&](const auto& e,
                           std::string_view field,
                           std::string_view unit,
                           const auto& fs)
    {
      const auto cls = e.class_name.full_name();
      if (const auto x = ext(cls, e.uid, fs); x && x->min < -kValueTol) {
        off.add(-x->min,
                std::format(
                    "{} '{}' {} = {:g} {}", cls, e.name, field, x->min, unit));
      }
    };
    const auto number =
        [&](const auto& e, std::string_view field, const OptReal& v)
    {
      if (v.value_or(0.0) < -kValueTol) {
        off.add(-v.value_or(0.0),
                std::format("{} '{}' {} = {:g} $/h",
                            e.class_name.full_name(),
                            e.name,
                            field,
                            v.value_or(0.0)));
      }
    };
    const ValueIndex<Fuel> fuels {m_system_->fuel_array};
    for (const auto& g : m_system_->generator_array) {
      // A negative `gcost` on top of a dearer fuel (a tax or gas-cost
      // correction) is no payment.
      if (!value_inactive(g.active)
          && (!g.fuel || lowest_price(g, fuels) < -kValueTol))
      {
        probe(g, "gcost", "$/MWh", g.gcost);
      }
    }
    for (const auto& d : m_system_->demand_array) {
      if (!value_inactive(d.active)) {
        probe(d, "fcost", "$/MWh", d.fcost);
        probe(d, "ecost", "$/MWh", d.ecost);
      }
    }
    for (const auto& l : m_system_->line_array) {
      if (!value_inactive(l.active)) {
        probe(l, "tcost", "$/MWh", l.tcost);
      }
    }
    for (const auto& b : m_system_->battery_array) {
      if (!value_inactive(b.active)) {
        probe(b, "charge_cost", "$/MWh", b.charge_cost);
        probe(b, "discharge_cost", "$/MWh", b.discharge_cost);
      }
    }
    for (const auto& c : m_system_->commitment_array) {
      if (!value_inactive(c.active)) {
        probe(c, "startup_cost", "$/start", c.startup_cost);
        probe(c, "shutdown_cost", "$/stop", c.shutdown_cost);
        number(c, "noload_cost", c.noload_cost);
      }
    }
    for (const auto& f : m_system_->fuel_array) {
      if (!value_inactive(f.active)) {
        probe(f, "price", "$/fuel unit", f.price);
      }
    }
    for (const auto& s : m_system_->gas_supply_array) {
      if (!value_inactive(s.active)) {
        probe(s, "cost", "$/gas unit", s.cost);
      }
    }
    warn(off, "negative cost(s)", " (the LP is paid to use them)");
  }

  void check_lines()
  {
    const ValueIndex<Bus> buses {m_system_->bus_array};
    ValueOffenders loops;
    ValueOffenders negative_r;
    for (const auto& line : m_system_->line_array) {
      if (value_inactive(line.active)) {
        continue;
      }
      if (const auto* a = buses.find(line.bus_a);
          a != nullptr && a == buses.find(line.bus_b))
      {
        loops.add(0.0, std::format("Line '{}'", line.name));
      }
      const auto r =
          ext(Line::class_name.full_name(), line.uid, line.resistance);
      if (r && r->min < 0.0) {
        negative_r.add(-r->min,
                       std::format("Line '{}' R = {:g}", line.name, r->min));
      }
    }
    ValueOffenders negative_load;
    for (const auto& d : m_system_->demand_array) {
      if (value_inactive(d.active)) {
        continue;
      }
      const auto l = ext(Demand::class_name.full_name(), d.uid, d.lmax);
      if (l && l->min < -kValueTol) {
        negative_load.add(
            -l->min, std::format("Demand '{}' lmax = {:g} MW", d.name, l->min));
      }
    }
    warn(loops, "line(s) with both ends at the same bus", "");
    warn(negative_r,
         "line(s) with negative resistance",
         " (normal only in the star equivalent of a transformer)");
    warn(negative_load,
         "demand(s) with negative lmax",
         " (model an injection with a Generator)");
  }

  /// The rules that `validate_planning` applies to inline values, here for
  /// the values that come from a table.
  void check_table_values()
  {
    const double tol =
        m_planning_->options.sanity_options.effective_profile_tolerance();
    ValueOffenders profiles;
    const auto probe = [&](const auto& array)
    {
      for (const auto& p : array) {
        if (value_inactive(p.active) || !from_table(p.profile)) {
          continue;
        }
        const auto cls = table_class(p);
        const auto x = ext(cls, p.uid, p.profile);
        if (x && (x->max > 1.0 + tol || x->min < -tol)) {
          profiles.add(
              std::max(x->max - 1.0, -x->min),
              std::format(
                  "{} '{}' range [{:g}, {:g}]", cls, p.name, x->min, x->max));
        }
      }
    };
    probe(m_system_->generator_profile_array);
    probe(m_system_->demand_profile_array);
    probe(m_system_->capacity_profile_array);

    ValueOffenders pmin;
    for (const auto& g : m_system_->generator_array) {
      if (value_inactive(g.active) || !from_table(g.pmin)) {
        continue;
      }
      const auto x = ext(Generator::class_name.full_name(), g.uid, g.pmin);
      if (x && x->min < -kValueTol) {
        pmin.add(-x->min,
                 std::format("Generator '{}' pmin = {:g} MW", g.name, x->min));
      }
    }
    warn(profiles, "table profile(s) with values outside [0, 1] p.u.", "");
    warn(pmin,
         "generator(s) with a negative pmin in a table",
         ", taken as 0 (model an absorption with a Demand)");
  }

  /// Lowest price [$/MWh] a generator can offer: `gcost` plus the fuel at
  /// its lowest price and heat rate.
  [[nodiscard]] double lowest_price(const Generator& g,
                                    const ValueIndex<Fuel>& fuels)
  {
    constexpr auto cls = Generator::class_name.full_name();
    const auto adder = ext(cls, g.uid, g.gcost);
    double price = adder ? adder->min : 0.0;
    const auto* fuel = g.fuel ? fuels.find(*g.fuel) : nullptr;
    if (fuel == nullptr) {
      return price;
    }
    const auto fp = ext(Fuel::class_name.full_name(), fuel->uid, fuel->price);
    auto hr = ext(cls, g.uid, g.heat_rate);
    for (const auto s : g.heat_rate_segments) {
      if (hr) {
        hr->add(s);
      } else {
        hr = Extrema {
            .min = s,
            .max = s,
        };
      }
    }
    if (fp && hr) {
      price += fp->min * (fp->min < 0.0 ? hr->max : hr->min);
    }
    return price;
  }

  [[nodiscard]] NegativeSource lowest_source()
  {
    NegativeSource src;
    const ValueIndex<Fuel> fuels {m_system_->fuel_array};
    const ValueIndex<Generator> generators {m_system_->generator_array};
    constexpr auto gen_cls = Generator::class_name.full_name();
    for (const auto& g : m_system_->generator_array) {
      if (value_inactive(g.active)) {
        continue;
      }
      const double price = lowest_price(g, fuels);
      src.add(price,
              std::format("Generator '{}' at {:g} $/MWh", g.name, price));
    }
    for (const auto& d : m_system_->demand_array) {
      if (value_inactive(d.active)) {
        continue;
      }
      if (const auto x = ext(Demand::class_name.full_name(), d.uid, d.fcost); x)
      {
        src.add(x->min,
                std::format("Demand '{}' fcost at {:g} $/MWh", d.name, x->min));
      }
    }
    // A flare lets the LP pay to burn gas: the plant fed by the terminal
    // then runs down to this price.
    for (const auto& t : m_system_->lng_terminal_array) {
      if (value_inactive(t.active) || !t.gas_node || !t.flare_enabled()) {
        continue;
      }
      const double per_lng =
          t.flare_cost.value_or(LngTerminal::default_flare_cost)
          * t.regas_factor.value_or(LngTerminal::default_regas_factor);
      double price = 0.0;
      for (const auto& link : t.generators) {
        const auto* g = generators.find(link.generator);
        if (g == nullptr || value_inactive(g->active)) {
          continue;
        }
        const auto adder = ext(gen_cls, g->uid, g->gcost);
        price = std::min(
            price, (adder ? adder->min : 0.0) - (per_lng * link.heat_rate));
      }
      src.add(price,
              std::format(
                  "LngTerminal '{}' gas flare at {:g} $/MWh", t.name, price));
    }
    return src;
  }

  /// A price below zero pays for any use of energy.  Lines that can book
  /// more loss than their flow gives, and batteries that can charge and
  /// discharge at once, collect it unless their own cost is higher.
  void check_price_source()
  {
    const auto src = lowest_source();
    if (src.count == 0) {
      return;
    }
    const PlanningOptionsLP opts(m_planning_->options);
    const double gain = -src.price;

    ValueOffenders lines;
    std::size_t linear = 0;
    if (!opts.use_single_bus() && !opts.lossless()) {
      for (const auto& l : m_system_->line_array) {
        if (value_inactive(l.active)) {
          continue;
        }
        const auto mode =
            line_losses::resolve_mode(l, opts, /*has_expansion=*/false);
        if (mode == LineLossesMode::none) {
          continue;
        }
        constexpr auto cls = Line::class_name.full_name();
        const auto r = ext(cls, l.uid, l.resistance);
        const auto lf = ext(cls, l.uid, l.lossfactor);
        const bool lossy = (r && r->max > 0.0) || (lf && lf->max > 0.0);
        if (!lossy) {
          continue;
        }
        if (mode == LineLossesMode::linear) {
          ++linear;  // no loss column: the loss cost does not apply
          lines.add(0.0, std::format("'{}'", l.name));
          continue;
        }
        const bool exact = l.loss_use_sos2.value_or(opts.loss_use_sos2())
            && l.loss_secant_segments.value_or(opts.loss_secant_segments()) > 1;
        if (!exact
            && gain > l.loss_thermal_cost.value_or(opts.loss_thermal_cost()))
        {
          lines.add(0.0, std::format("'{}'", l.name));
        }
      }
    }

    ValueOffenders batteries;
    double battery_cost = 0.0;
    for (const auto& b : m_system_->battery_array) {
      if (value_inactive(b.active) || b.commitment.value_or(false)
          || b.mode_binary.value_or(opts.battery_mode_binary()))
      {
        continue;
      }
      const double cost = b.cost_eps.value_or(opts.battery_cost_eps());
      double needed = gain;  // one signed flow: a spill pays the price
      if (opts.battery_flow_mode(b.flow_mode) != BatteryFlowMode::single) {
        constexpr auto cls = Battery::class_name.full_name();
        const auto lowest = [&](const auto& fs, double unset)
        {
          const auto x = ext(cls, b.uid, fs);
          return x ? x->min : unset;
        };
        const double eta =
            lowest(b.input_efficiency, 1.0) * lowest(b.output_efficiency, 1.0);
        needed = ((gain * (1.0 - eta)) - lowest(b.charge_cost, 0.0)
                  - (eta * lowest(b.discharge_cost, 0.0)))
            / (1.0 + eta);
      }
      if (needed > cost + kValueTol) {
        batteries.add(needed, std::format("'{}'", b.name));
        battery_cost = std::max(battery_cost, needed);
      }
    }
    if (lines.count() == 0 && batteries.count() == 0) {
      return;
    }

    std::string text = std::format(
        "Input check: {} input price(s) below 0, the lowest {}: the LP can "
        "collect it with fictitious losses",
        src.count,
        src.label);
    if (lines.count() > 0) {
      text += std::format(
          " in {} line(s) ({}; needs loss_thermal_cost >= "
          "{:.4g} $/MWh{})",
          lines.count(),
          lines.top(),
          gain,
          linear > 0 ? std::format(", no effect on the {} in linear "
                                   "mode",
                                   linear)
                     : std::string {});
    }
    if (batteries.count() > 0) {
      text += std::format(
          "{} in {} battery(ies) ({}; needs battery_cost_eps "
          ">= {:.4g} $/MWh)",
          lines.count() > 0 ? " and" : "",
          batteries.count(),
          batteries.top(),
          battery_cost);
    }
    text +=
        ". Not covered: negative prices from the angular coupling of the "
        "network or from must-run surplus";
    m_result_->warnings.push_back(std::move(text));
  }

  /// Table fields that the rules of `validate_planning` look at only when
  /// they are inline.
  void log_unread_fields() const
  {
    std::size_t impedance = 0;
    for (const auto& l : m_system_->line_array) {
      impedance += (from_table(l.reactance) ? 1U : 0U)
          + (from_table(l.voltage) ? 1U : 0U)
          + (from_table(l.resistance) ? 1U : 0U);
    }
    std::size_t rewards = 0;
    for (const auto& fr : m_system_->flow_right_array) {
      rewards +=
          (from_table(fr.uvalue) ? 1U : 0U) + (from_table(fr.fcost) ? 1U : 0U);
    }
    if (impedance + rewards > 0) {
      SPDLOG_INFO(
          "Input check: {} table field(s) not read by the sanity rules (line "
          "impedance {}, water-right rewards {})",
          impedance + rewards,
          impedance,
          rewards);
    }
  }
};

}  // namespace

void check_input_values(ValidationResult& result,
                        const Planning& planning,
                        input_sched::Resolver& res)
{
  ValueChecker(result, planning, res).run();
}

}  // namespace gtopt
