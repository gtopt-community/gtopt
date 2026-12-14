// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      coherence_checks.cpp
 * @brief Coherence validators V1–V5
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <map>
#include <numeric>
#include <ranges>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/bus_lp.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/inertia_provision_lp.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sha256.hpp>
#include <gtopt/stage_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validation/coherence.hpp>

namespace gtopt::coherence
{
namespace
{

/// (field name, (reference value, candidate value))
using CohField = std::pair<std::string_view, std::pair<double, double>>;

using Rows = std::map<std::pair<std::string, Uid>, const acpf::NetworkRow*>;

/// The network rows of @p side by (kind, uid).
[[nodiscard]] Rows coh_index_rows(const CoherenceSide& side)
{
  Rows rows;
  for (const auto& r : side.network) {
    rows[{r.kind, r.uid}] = &r;
  }
  return rows;
}

[[nodiscard]] std::string_view coh_class(std::string_view kind)
{
  return kind == "bus" ? "Bus" : "Line";
}

void coh_add(ValidationResult& res,
             bool error,
             std::string_view rule,
             std::string_view element_class,
             Uid uid,
             std::string_view field,
             std::string value,
             std::string message)
{
  DiagnosticMeta meta {
      .rule = std::string {rule},
      .element_class = std::string {element_class},
      .uid = std::format("{}", uid),
      .field = std::string {field},
      .value = std::move(value),
  };
  if (error) {
    res.add_error(std::move(message), std::move(meta));
  } else {
    res.add_warning(std::move(message), std::move(meta));
  }
}

// ── V1 network parameters ────────────────────────────────────────────────

void coh_v1_network(ValidationResult& res, const CoherenceCase& c)
{
  const auto& ref = c.reference;
  const auto& cand = c.candidate;
  // lines the planning took out of plain KVL (a tie or a DC link)
  for (const auto& k : ref.kvl_reclassified) {
    coh_add(res,
            /*error=*/false,
            "V1.kvl_reclassified",
            "Line",
            k.uid,
            "kind",
            k.kind,
            std::format("V1: line {} (X = {:g} {} at {:g} kV) is a {} in the "
                        "{} LP, an AC branch in {}: LP flow {:.3f} MW, AC "
                        "flow {:.3f} MW",
                        k.uid,
                        k.x_ohm,
                        k.kv > 0.0 ? "Ω" : "p.u.",
                        k.kv,
                        k.kind == "dc" ? "DC link" : "zero-impedance tie",
                        ref.label,
                        cand.label,
                        k.flow_lp_mw,
                        k.flow_ac_mw));
  }
  // zero-impedance branches treated differently by the two tools
  if (!ref.zero_impedance_mode.empty() && !cand.zero_impedance_mode.empty()
      && ref.zero_impedance_mode != cand.zero_impedance_mode)
  {
    for (const auto& r : ref.network) {
      if (r.kind == "ac" && std::hypot(r.r, r.x) < acpf::k_min_branch_z) {
        coh_add(res,
                /*error=*/false,
                "V1.zero_impedance",
                "Line",
                r.uid,
                "zero_impedance_mode",
                cand.zero_impedance_mode,
                std::format("V1: line {} has zero impedance; {} treats it "
                            "as '{}', {} as '{}'",
                            r.uid,
                            ref.label,
                            ref.zero_impedance_mode,
                            cand.label,
                            cand.zero_impedance_mode));
      }
    }
  }
  const auto cand_rows = coh_index_rows(cand);
  const std::set<Uid> repaired(c.repaired_lines.begin(),
                               c.repaired_lines.end());
  for (const auto& r : ref.network) {
    const auto it = cand_rows.find({r.kind, r.uid});
    if (it == cand_rows.end()) {
      continue;  // V2
    }
    const auto& o = *it->second;
    const std::array<CohField, 6> fields {{
        {"r", {r.r, o.r}},
        {"x", {r.x, o.x}},
        {"b", {r.b, o.b}},
        {"tap", {r.tap, o.tap}},
        {"shift_deg", {r.shift_deg, o.shift_deg}},
        {"kv", {r.kv, o.kv}},
    }};
    const bool is_repaired = r.kind != "bus" && repaired.contains(r.uid);
    for (const auto& [field, vals] : fields) {
      const auto [a, b] = vals;
      if (same_value(a, b, c.tol)) {
        continue;
      }
      coh_add(res,
              !is_repaired,
              is_repaired ? "V1.repaired" : "V1.parameter",
              coh_class(r.kind),
              r.uid,
              field,
              std::format("{:.9e}", b),
              std::format("V1: {} {} {}: {} = {:.9e}, {} = {:.9e}{}",
                          r.kind,
                          r.uid,
                          field,
                          ref.label,
                          a,
                          cand.label,
                          b,
                          is_repaired ? " (a declared network repair)" : ""));
    }
  }
}

// ── V2 topology ──────────────────────────────────────────────────────────

/// bus uid → the smallest bus uid of its AC island
[[nodiscard]] std::map<Uid, Uid> coh_islands(const CoherenceSide& side)
{
  std::map<Uid, Uid> parent;
  for (const auto& r : side.network) {
    if (r.kind == "bus") {
      parent[r.uid] = r.uid;
    }
  }
  const auto find = [&](Uid u)
  {
    while (parent[u] != u) {
      parent[u] = parent[parent[u]];
      u = parent[u];
    }
    return u;
  };
  for (const auto& r : side.network) {
    if (r.kind != "ac" || !parent.contains(r.bus_a)
        || !parent.contains(r.bus_b))
    {
      continue;
    }
    const auto a = find(r.bus_a);
    const auto b = find(r.bus_b);
    if (a != b) {
      parent[std::max(a, b)] = std::min(a, b);
    }
  }
  std::map<Uid, Uid> island;
  for (const auto& [u, p] : parent) {
    island[u] = find(u);
  }
  return island;
}

// ── V1 ratings, element counts, one reference bus per island ─────────────

[[nodiscard]] bool coh_no_rating(double mw, const CoherenceTolerances& tol)
{
  return !std::isfinite(mw) || mw >= tol.rating_sentinel_mw;
}

void coh_v1_ratings(ValidationResult& res, const CoherenceCase& c)
{
  std::map<Uid, const LineData*> cand;
  for (const auto& l : c.candidate.lines) {
    cand[l.uid] = &l;
  }
  for (const auto& l : c.reference.lines) {
    const auto it = cand.find(l.uid);
    if (it == cand.end()) {
      continue;
    }
    const double a = l.rating_mw;
    const double b = it->second->rating_mw;
    const bool na = coh_no_rating(a, c.tol);
    const bool nb = coh_no_rating(b, c.tol);
    if (na && nb) {
      continue;
    }
    if (na != nb) {
      coh_add(res,
              /*error=*/true,
              "V1.rating_lost",
              "Line",
              l.uid,
              "rating",
              std::format("{:g}", b),
              std::format("V1: line {} is rated {:g} MW in {} but has {} in "
                          "{} (a placeholder at or above {:g} MW is no "
                          "rating)",
                          l.uid,
                          na ? b : a,
                          na ? c.candidate.label : c.reference.label,
                          std::isfinite(na ? a : b)
                              ? std::format("{:g} MW", na ? a : b)
                              : std::string {"none"},
                          na ? c.reference.label : c.candidate.label,
                          c.tol.rating_sentinel_mw));
    } else if (std::abs(a - b) > c.tol.rating_tol_mw) {
      coh_add(res,
              /*error=*/true,
              "V1.rating",
              "Line",
              l.uid,
              "rating",
              std::format("{:g}", b),
              std::format("V1: line {} rating: {} = {:g} MW, {} = {:g} MW",
                          l.uid,
                          c.reference.label,
                          a,
                          c.candidate.label,
                          b));
    }
  }
}

[[nodiscard]] std::map<std::string, int, std::less<>> coh_counts(
    const CoherenceSide& side)
{
  return side.element_counts;
}

void coh_v1_counts(ValidationResult& res, const CoherenceCase& c)
{
  const auto a = coh_counts(c.reference);
  const auto b = coh_counts(c.candidate);
  for (const auto& [kind, na] : a) {
    const auto it = b.find(kind);
    if (it == b.end() || it->second == na) {
      continue;  // a type the candidate does not count is unknown there
    }
    coh_add(res,
            /*error=*/true,
            "V1.count",
            kind,
            Uid {0},
            "count",
            std::format("{}", it->second),
            std::format("V1: {} count: {} = {}, {} = {}",
                        kind,
                        c.reference.label,
                        na,
                        c.candidate.label,
                        it->second));
  }
}

void coh_v1_reference_side(ValidationResult& res, const CoherenceSide& side)
{
  for (const auto s : side.implicit_reference_buses) {
    coh_add(res,
            /*error=*/false,
            "V1.reference_implicit",
            "Bus",
            s,
            "reference",
            std::format("{}", s),
            std::format("V1: the island of bus {} declares no reference bus "
                        "in {}; the tool pins bus {} (declare it so every "
                        "tool uses the same slack)",
                        s,
                        side.label,
                        s));
  }
  if (side.network.empty()) {
    return;
  }
  const auto islands = coh_islands(side);
  std::map<Uid, int> size;
  for (const auto& [bus, isl] : islands) {
    ++size[isl];
  }
  std::map<Uid, std::vector<Uid>> refs;
  for (const auto s : side.slack_buses) {
    if (const auto it = islands.find(s); it != islands.end()) {
      refs[it->second].push_back(s);
    }
  }
  for (const auto& [isl, n] : size) {
    const auto it = refs.find(isl);
    const std::size_t k = it == refs.end() ? 0 : it->second.size();
    if (k == 1 || (k == 0 && n == 1)) {
      continue;  // a lone bus needs no reference
    }
    coh_add(res,
            /*error=*/true,
            "V1.reference",
            "Bus",
            isl,
            "reference",
            std::format("{}", k),
            std::format("V1: the island of bus {} ({} buses) has {} "
                        "reference buses in {} (one wanted)",
                        isl,
                        n,
                        k,
                        side.label));
  }
}

void coh_v1_more(ValidationResult& res, const CoherenceCase& c)
{
  coh_v1_ratings(res, c);
  coh_v1_counts(res, c);
  coh_v1_reference_side(res, c.reference);
  coh_v1_reference_side(res, c.candidate);
}

// ── V2 p.u. lines need a base; no R / angle / shift on them (#968) ───────

/// The p.u. AC lines of @p side (no voltage) that declare no base MVA;
/// emits V2.per_unit_extra on every p.u. line.
std::vector<Uid> coh_v2_base_side(ValidationResult& res,
                                  const CoherenceSide& side,
                                  const CoherenceTolerances& tol)
{
  std::vector<Uid> undeclared;
  // only impedance branches (a DC link has no p.u. impedance)
  std::set<Uid> ac;
  for (const auto& r : side.network) {
    if (r.kind == "ac") {
      ac.insert(r.uid);
    }
  }
  for (const auto& l : side.lines) {
    if (l.kv > 0.0 || (!side.network.empty() && !ac.contains(l.uid))) {
      continue;
    }
    if (!side.base_mva_declared) {
      undeclared.push_back(l.uid);
    }
    if (!tol.reject_per_unit_extras) {
      continue;
    }
    const std::array<std::pair<std::string_view, double>, 3> extras {{
        {"resistance", l.r},
        {"angle_max_deg", l.angle_max_deg},
        {"phase_shift_deg", l.shift_deg},
    }};
    for (const auto& [field, v] : extras) {
      if (std::isfinite(v) && v != 0.0) {
        coh_add(res,
                /*error=*/true,
                "V2.per_unit_extra",
                "Line",
                l.uid,
                field,
                std::format("{:g}", v),
                std::format("V2: p.u. line {} of {} has {} = {:g}, applied "
                            "on the wrong base; give the "
                            "line a voltage",
                            l.uid,
                            side.label,
                            field,
                            v));
      }
    }
  }
  return undeclared;
}

void coh_v2_base(ValidationResult& res, const CoherenceCase& c)
{
  const std::array<const CoherenceSide*, 2> sides {&c.reference, &c.candidate};
  std::array<std::vector<Uid>, 2> undeclared {
      coh_v2_base_side(res, c.reference, c.tol),
      coh_v2_base_side(res, c.candidate, c.tol),
  };
  if (undeclared[0].empty() && undeclared[1].empty()) {
    return;
  }
  const auto first_uids = [](const std::vector<Uid>& u)
  {
    std::string s;
    for (std::size_t i = 0; i < std::min<std::size_t>(u.size(), 5); ++i) {
      s += std::format("{}{}", i == 0 ? "" : ", ", u[i]);
    }
    return u.size() > 5 ? s + ", ..." : s;
  };
  // a side with undeclared p.u. lines must resolve a base; two resolved
  // bases must agree; then the gap is the documented default: a warning
  std::string detail;
  bool error = false;
  for (std::size_t i = 0; i < 2; ++i) {
    if (undeclared[i].empty()) {
      continue;
    }
    const double base = sides[i]->effective_base_mva;
    error = error || !(base > 0.0);
    detail += std::format(
        "{}{} p.u. line(s) of {} ({}) resolve to {}",
        detail.empty() ? "" : "; ",
        undeclared[i].size(),
        sides[i]->label,
        first_uids(undeclared[i]),
        base > 0.0 ? std::format("{:g} MVA", base) : std::string {"no base"});
  }
  const double ba = c.reference.effective_base_mva;
  const double bb = c.candidate.effective_base_mva;
  const bool differ = ba > 0.0 && bb > 0.0 && ba != bb;
  error = error || differ;
  const auto n = undeclared[0].size() + undeclared[1].size();
  coh_add(res,
          error,
          error ? "V2.base" : "V2.base_implicit",
          "Line",
          Uid {0},
          "base_mva",
          std::format("{}", n),
          std::format("V2: {} declare no base MVA: {}{}",
                      n == 1 ? "a p.u. line does" : "p.u. lines",
                      detail,
                      differ ? std::format(" (the effective bases differ: "
                                           "{} {:g} MVA, {} {:g} MVA)",
                                           c.reference.label,
                                           ba,
                                           c.candidate.label,
                                           bb)
                             : std::string {}));
}

void coh_v2_topology(ValidationResult& res, const CoherenceCase& c)
{
  coh_v2_base(res, c);
  const auto& ref = c.reference;
  const auto& cand = c.candidate;
  const auto ref_rows = coh_index_rows(ref);
  const auto cand_rows = coh_index_rows(cand);
  const std::set<Uid> as_inj(cand.dc_links_as_injections.begin(),
                             cand.dc_links_as_injections.end());
  for (const auto& [key, row] : ref_rows) {
    if (key.first == "dc" && !cand_rows.contains(key)
        && as_inj.contains(key.second))
    {
      coh_add(res,
              /*error=*/false,
              "V2.dc_link",
              "Line",
              key.second,
              "model",
              "constant_injections",
              std::format("V2: dc_link {} modelled as constant injections "
                          "in {}",
                          key.second,
                          cand.label));
    } else if (!cand_rows.contains(key)) {
      coh_add(res,
              /*error=*/true,
              "V2.missing",
              coh_class(key.first),
              key.second,
              {},
              {},
              std::format("V2: {} {} of {} is missing in {}",
                          key.first,
                          key.second,
                          ref.label,
                          cand.label));
    } else if (key.first != "bus"
               && (row->bus_a != cand_rows.at(key)->bus_a
                   || row->bus_b != cand_rows.at(key)->bus_b))
    {
      const auto& o = *cand_rows.at(key);
      coh_add(res,
              /*error=*/true,
              "V2.ends",
              coh_class(key.first),
              key.second,
              "bus_a/bus_b",
              std::format("{}-{}", o.bus_a, o.bus_b),
              std::format("V2: {} {} joins {}-{} in {} but {}-{} in {}",
                          key.first,
                          key.second,
                          row->bus_a,
                          row->bus_b,
                          ref.label,
                          o.bus_a,
                          o.bus_b,
                          cand.label));
    }
  }
  for (const auto& [key, row] : cand_rows) {
    if (!ref_rows.contains(key)) {
      coh_add(res,
              /*error=*/true,
              "V2.extra",
              coh_class(key.first),
              key.second,
              {},
              {},
              std::format("V2: {} {} of {} is not in {}",
                          key.first,
                          key.second,
                          cand.label,
                          ref.label));
    }
  }
  // the same islands (compared by their smallest bus)
  const auto ri = coh_islands(ref);
  const auto ci = coh_islands(cand);
  for (const auto& [bus, isl] : ri) {
    const auto it = ci.find(bus);
    if (it != ci.end() && it->second != isl) {
      coh_add(res,
              /*error=*/true,
              "V2.island",
              "Bus",
              bus,
              "island",
              std::format("{}", it->second),
              std::format("V2: bus {} is in the island of bus {} in {} but "
                          "of bus {} in {}",
                          bus,
                          isl,
                          ref.label,
                          it->second,
                          cand.label));
    }
  }
  // the slack of every candidate island is the reference bus there
  std::map<Uid, Uid> ref_slack;  // island → reference bus
  for (const auto s : ref.slack_buses) {
    if (const auto it = ri.find(s); it != ri.end()) {
      ref_slack.try_emplace(it->second, s);
    }
  }
  for (const auto s : cand.slack_buses) {
    const auto it = ri.find(s);
    if (it == ri.end()) {
      continue;  // a missing bus: reported above
    }
    const auto rs = ref_slack.find(it->second);
    if (rs != ref_slack.end() && rs->second != s) {
      coh_add(res,
              /*error=*/true,
              "V2.slack",
              "Bus",
              s,
              "slack",
              std::format("{}", s),
              std::format("V2: the {} slack of the island of bus {} is bus "
                          "{}, the {} reference is bus {}",
                          cand.label,
                          it->second,
                          s,
                          ref.label,
                          rs->second));
    }
  }
}

// ── V3 machines ──────────────────────────────────────────────────────────

void coh_v3_machines(ValidationResult& res, const CoherenceCase& c)
{
  const auto& ref = c.reference;
  const auto& cand = c.candidate;
  /// gtopt side, where an effective value comes from (empty: unknown).
  const auto origin = [](const MachineRow& row, std::string_view field)
  {
    const auto& src = field == "h" ? row.h_source : row.mbase_source;
    if (src == "generator") {
      return std::string_view {"inherited from Generator"};
    }
    if (src == "inertia_provision") {
      return std::string_view {"set on InertiaProvision"};
    }
    return std::string_view {};
  };
  std::map<Uid, const MachineRow*> cand_m;
  for (const auto& m : cand.machines) {
    cand_m[m.uid] = &m;
  }
  for (const auto& m : ref.machines) {
    const auto it = cand_m.find(m.uid);
    if (it == cand_m.end()) {
      continue;
    }
    const auto& o = *it->second;
    const std::array<CohField, 2> fields {{
        {"mbase", {m.mbase, o.mbase}},
        {"h", {m.h, o.h}},
    }};
    for (const auto& [field, vals] : fields) {
      const auto [a, b] = vals;
      // a value the reference does not give is the candidate's own data
      if (std::isnan(a) || same_value(a, b, c.tol)) {
        continue;
      }
      // name the origin of each side's value (direct vs inherited) so
      // the user sees which gtopt field contradicts the dynamic model
      std::string note;
      if (const auto s = origin(m, field); !s.empty()) {
        note += std::format("; {} {}: {}", ref.label, field, s);
      }
      if (const auto s = origin(o, field); !s.empty()) {
        note += std::format("; {} {}: {}", cand.label, field, s);
      }
      coh_add(res,
              /*error=*/true,
              "V3.machine",
              "Generator",
              m.uid,
              field,
              std::format("{:.9e}", b),
              std::format("V3: generator {} {}: {} = {:.9e}, {} = {:.9e}{}",
                          m.uid,
                          field,
                          ref.label,
                          a,
                          cand.label,
                          b,
                          note));
    }
  }
  // status per block: a reference unit off is off in the candidate; a
  // candidate unit in service has a model
  std::map<std::pair<BlockKey, Uid>, int> ref_status;
  for (const auto& u : ref.units) {
    ref_status[{u.k, u.uid}] = u.status;
  }
  std::set<Uid> reported;
  for (const auto& u : cand.units) {
    if (u.status == 0) {
      continue;
    }
    const auto it = ref_status.find({u.k, u.uid});
    if (it != ref_status.end() && it->second == 0) {
      coh_add(res,
              /*error=*/true,
              "V3.status",
              "Generator",
              u.uid,
              "status",
              "1",
              std::format("V3: generator {} is in service in {} block s{} "
                          "t{} b{} but off in {}",
                          u.uid,
                          cand.label,
                          u.k.scenario,
                          u.k.stage,
                          u.k.block,
                          ref.label));
    }
    // a machine row with `modeled = false` is an explicit unmodeled unit
    if (!cand_m.contains(u.uid) && !reported.contains(u.uid)) {
      reported.insert(u.uid);
      coh_add(res,
              /*error=*/true,
              "V3.model",
              "Generator",
              u.uid,
              "model",
              {},
              std::format("V3: generator {} is in service in {} without a "
                          "dynamic model or an explicit unmodeled entry",
                          u.uid,
                          cand.label));
    }
  }
}

// ── V3 generator data: per side, limits, unit count, table hash ──────────

void coh_v3_side(ValidationResult& res, const CoherenceSide& side)
{
  for (const auto& m : side.machines) {
    if (m.pmin < 0.0) {
      coh_add(res,
              /*error=*/false,
              "V3.pmin_negative",
              "Generator",
              m.uid,
              "pmin",
              std::format("{:g}", m.pmin),
              std::format("V3: generator {} of {} has pmin = {:g} MW < 0 "
                          "(an absorbing range; gtopt clamps it at 0, "
                          ")",
                          m.uid,
                          side.label,
                          m.pmin));
    }
    const bool has_q = std::isfinite(m.qmin) || std::isfinite(m.qmax);
    if (std::isfinite(m.qmin) && m.qmin == m.qmax) {
      coh_add(res,
              /*error=*/false,
              "V3.q_fixed",
              "Generator",
              m.uid,
              "qmin/qmax",
              std::format("{:g}", m.qmin),
              std::format("V3: generator {} of {} has qmin = qmax = {:g} "
                          "MVAr (a fixed-Q unit, no voltage control)",
                          m.uid,
                          side.label,
                          m.qmin));
    }
    if (has_q && std::isnan(m.vset)) {
      coh_add(res,
              /*error=*/true,
              "V3.q_without_vset",
              "Generator",
              m.uid,
              "vset",
              {},
              std::format("V3: generator {} of {} has Q limits [{:g}, {:g}] "
                          "MVAr but no vset: the AC-OPF ignores them "
                          "",
                          m.uid,
                          side.label,
                          m.qmin,
                          m.qmax));
    }
  }
}

void coh_v3_more(ValidationResult& res, const CoherenceCase& c)
{
  coh_v3_side(res, c.reference);
  coh_v3_side(res, c.candidate);
  std::map<Uid, const MachineRow*> cand_m;
  for (const auto& m : c.candidate.machines) {
    cand_m[m.uid] = &m;
  }
  for (const auto& m : c.reference.machines) {
    const auto it = cand_m.find(m.uid);
    if (it == cand_m.end()) {
      continue;
    }
    const auto& o = *it->second;
    const std::array<CohField, 2> fields {{
        {"pmin", {m.pmin, o.pmin}},
        {"pmax", {m.pmax, o.pmax}},
    }};
    for (const auto& [field, vals] : fields) {
      const auto [a, b] = vals;
      if (std::isnan(a) || std::isnan(b) || same_value(a, b, c.tol)) {
        continue;
      }
      coh_add(res,
              /*error=*/true,
              "V3.limits",
              "Generator",
              m.uid,
              field,
              std::format("{:.9e}", b),
              std::format("V3: generator {} {}: {} = {:g} MW, {} = {:g} MW",
                          m.uid,
                          field,
                          c.reference.label,
                          a,
                          c.candidate.label,
                          b));
    }
    if (m.units != o.units) {
      coh_add(res,
              /*error=*/true,
              "V3.unit_count",
              "Generator",
              m.uid,
              "units",
              std::format("{}", o.units),
              std::format("V3: generator {} stands for {} unit(s) in {} but "
                          "{} in {} (inertia and Q scale with the count)",
                          m.uid,
                          m.units,
                          c.reference.label,
                          o.units,
                          c.candidate.label));
    }
  }
  // the table hash: the field rules above name each value; the hash
  // speaks when the unit sets differ (a unit on one side only)
  std::set<Uid> ua;
  std::set<Uid> ub;
  for (const auto& m : c.reference.machines) {
    ua.insert(m.uid);
  }
  for (const auto& m : c.candidate.machines) {
    ub.insert(m.uid);
  }
  if (!ua.empty() && !ub.empty() && ua != ub) {
    const auto ha = machine_table_sha256(c.reference);
    const auto hb = machine_table_sha256(c.candidate);
    {
      coh_add(res,
              /*error=*/true,
              "V3.hash",
              "Generator",
              Uid {0},
              "table_sha256",
              hb,
              std::format("V3: the unit sets differ ({} units in {}, {} in "
                          "{}): the (unit, pmin, pmax, qmin, qmax, vset, h, "
                          "mbase, units) table hashes are {} and {}",
                          ua.size(),
                          c.reference.label,
                          ub.size(),
                          c.candidate.label,
                          ha,
                          hb));
    }
  }
}

// ── V4 operating point ───────────────────────────────────────────────────

void coh_v4_points(ValidationResult& res,
                   const CoherenceCase& c,
                   const std::vector<PointRow>& ref_rows,
                   const std::vector<PointRow>& cand_rows,
                   std::string_view element_class)
{
  std::map<std::pair<BlockKey, Uid>, double> ref_p;
  for (const auto& u : ref_rows) {
    ref_p[{u.k, u.uid}] = u.status != 0 ? u.p : 0.0;
  }
  for (const auto& u : cand_rows) {
    const auto it = ref_p.find({u.k, u.uid});
    if (it == ref_p.end()) {
      continue;
    }
    const double p = u.status != 0 ? u.p : 0.0;
    if (std::abs(p - it->second) <= c.tol.p_tol_mw) {
      continue;
    }
    coh_add(res,
            /*error=*/true,
            "V4.p",
            element_class,
            u.uid,
            "p",
            std::format("{:.6f}", p),
            std::format("V4: {} {} block s{} t{} b{}: P {} = {:.6f} MW, {} "
                        "= {:.6f} MW (tolerance {:g} MW)",
                        element_class,
                        u.uid,
                        u.k.scenario,
                        u.k.stage,
                        u.k.block,
                        c.reference.label,
                        it->second,
                        c.candidate.label,
                        p,
                        c.tol.p_tol_mw));
  }
}

void coh_v4_operating_point(ValidationResult& res, const CoherenceCase& c)
{
  coh_v4_points(res, c, c.reference.units, c.candidate.units, "Generator");
  coh_v4_points(res, c, c.reference.demands, c.candidate.demands, "Demand");
  for (const auto& l : c.losses) {
    const double extra = l.ac_mw - l.dc_mw;
    if (!(std::abs(extra) > c.tol.loss_tol_mw)) {
      continue;
    }
    coh_add(res,
            /*error=*/false,
            "V4.losses",
            "Block",
            Uid {l.k.block},
            "ac_minus_dc_loss",
            std::format("{:.6f}", extra),
            std::format("V4: block s{} t{} b{}: AC − DC losses {:.6f} MW "
                        "exceed {:g} MW",
                        l.k.scenario,
                        l.k.stage,
                        l.k.block,
                        extra,
                        c.tol.loss_tol_mw));
  }
}

// ── V4 AC completeness and the loss-PWL range ────────────────────────────

[[nodiscard]] AcTotals coh_totals(const CoherenceSide& side)
{
  auto t = side.totals;
  double ch = 0.0;
  double sh = 0.0;
  for (const auto& r : side.network) {
    (r.kind == "bus" ? sh : ch) += r.kind == "dc" ? 0.0 : r.b;
  }
  if (std::isnan(t.charging_mvar)) {
    t.charging_mvar = ch;
  }
  if (std::isnan(t.shunt_b_mvar)) {
    t.shunt_b_mvar = sh;
  }
  return t;
}

// ── V4 ZIP load model ────────────────────────────────────────────────────

/// The ZIP composition (`Demand.zip`) must be the same on both sides:
/// it is the load model of the stability hand-off.
void coh_v4_zip(ValidationResult& res, const CoherenceCase& c)
{
  std::map<Uid, const ZipRow*> cand_z;
  for (const auto& z : c.candidate.zips) {
    cand_z[z.uid] = &z;
  }
  for (const auto& z : c.reference.zips) {
    const auto it = cand_z.find(z.uid);
    if (it == cand_z.end()) {
      continue;
    }
    const auto& o = *it->second;
    const std::array<CohField, 6> fields {{
        {"pz", {z.pz, o.pz}},
        {"pi", {z.pi, o.pi}},
        {"pp", {z.pp, o.pp}},
        {"qz", {z.qz, o.qz}},
        {"qi", {z.qi, o.qi}},
        {"qp", {z.qp, o.qp}},
    }};
    for (const auto& [field, vals] : fields) {
      const auto [a, b] = vals;
      // a coefficient either side does not give is that side's own data
      if (std::isnan(a) || std::isnan(b) || same_value(a, b, c.tol)) {
        continue;
      }
      coh_add(res,
              /*error=*/true,
              "V4.zip",
              "Demand",
              z.uid,
              field,
              std::format("{:.9e}", b),
              std::format("V4: demand {} zip {}: {} = {:.9e}, {} = {:.9e}",
                          z.uid,
                          field,
                          c.reference.label,
                          a,
                          c.candidate.label,
                          b));
    }
  }
}

void coh_v4_more(ValidationResult& res, const CoherenceCase& c)
{
  const auto a = coh_totals(c.reference);
  const auto b = coh_totals(c.candidate);
  const std::array<std::tuple<std::string_view, double, double>, 6> tot {{
      {"charging_mvar", a.charging_mvar, b.charging_mvar},
      {"shunt_b_mvar", a.shunt_b_mvar, b.shunt_b_mvar},
      {"shunt_g_mw", a.shunt_g_mw, b.shunt_g_mw},
      {"qd_mvar", a.qd_mvar, b.qd_mvar},
      {"zload_p_mw", a.zload_p_mw, b.zload_p_mw},
      {"zload_q_mvar", a.zload_q_mvar, b.zload_q_mvar},
  }};
  for (const auto& [field, x, y] : tot) {
    if (std::isnan(x) || std::isnan(y)) {
      continue;
    }
    const double scale = std::max(std::abs(x), std::abs(y));
    if (std::abs(x - y)
        <= std::max(c.tol.total_abs_tol, c.tol.total_rel_tol * scale))
    {
      continue;
    }
    coh_add(res,
            /*error=*/true,
            "V4.total",
            "System",
            Uid {0},
            field,
            std::format("{:.6f}", y),
            std::format("V4: total {}: {} = {:.6f}, {} = {:.6f}",
                        field,
                        c.reference.label,
                        x,
                        c.candidate.label,
                        y));
  }
  for (const auto* side : {&c.reference, &c.candidate}) {
    for (const auto& l : side->lines) {
      if (l.losses && coh_no_rating(l.rating_mw, c.tol)) {
        coh_add(res,
                /*error=*/false,
                "V4.loss_range",
                "Line",
                l.uid,
                "rating",
                std::format("{:g}", l.rating_mw),
                std::format("V4: line {} of {} models losses over the "
                            "rating {:g} MW (none or a placeholder): the "
                            "loss PWL spans an unphysical range "
                            "",
                            l.uid,
                            side->label,
                            l.rating_mw));
      }
    }
  }
}

// ── V5 Q and V ───────────────────────────────────────────────────────────

void coh_v5_qv(ValidationResult& res, const CoherenceCase& c)
{
  std::map<Uid, const MachineRow*> cand_m;
  for (const auto& m : c.candidate.machines) {
    cand_m[m.uid] = &m;
  }
  for (const auto& m : c.reference.machines) {
    const auto it = cand_m.find(m.uid);
    if (it == cand_m.end()) {
      continue;
    }
    const auto& o = *it->second;
    const std::array<CohField, 3> fields {{
        {"vset", {m.vset, o.vset}},
        {"qmin", {m.qmin, o.qmin}},
        {"qmax", {m.qmax, o.qmax}},
    }};
    for (const auto& [field, vals] : fields) {
      const auto [a, b] = vals;
      if (same_value(a, b, c.tol)) {
        continue;
      }
      coh_add(res,
              /*error=*/true,
              "V5.qv",
              "Generator",
              m.uid,
              field,
              std::format("{:.9e}", b),
              std::format("V5: generator {} {}: {} = {:.9e}, {} = {:.9e}",
                          m.uid,
                          field,
                          c.reference.label,
                          a,
                          c.candidate.label,
                          b));
    }
  }
}

// ── V5 the operating-point hand-off ──────────────────────────────────────

void coh_v5_handoff(ValidationResult& res, const CoherenceCase& c)
{
  const double s = c.tol.s_base_mva;
  for (const auto& h : c.handoff) {
    const double dp = h.p_init_mw - h.p_ref_mw;
    const double dq = h.q_init_mvar - h.q_ref_mvar;
    const double dv = h.v_init_pu - h.v_ref_pu;
    const auto over = [&](double d, double base)
    { return std::isfinite(d) && std::abs(d) / base > c.tol.handoff_tol_pu; };
    if (h.slack) {
      if (over(dp, s) || over(dq, s)) {
        coh_add(res,
                /*error=*/false,
                "V5.slack",
                "Generator",
                h.uid,
                "slack",
                std::format("{:.6f}", dp),
                std::format("V5: the {} slack unit {} absorbs ΔP = {:.6f} MW, "
                            "ΔQ = {:.6f} MVAr over the {} point (not AC "
                            "feasible as handed off)",
                            c.candidate.label,
                            h.uid,
                            dp,
                            dq,
                            c.reference.label));
      }
      continue;
    }
    if (over(dp, s) || over(dq, s) || over(dv, 1.0)) {
      coh_add(res,
              /*error=*/true,
              "V5.handoff",
              "Generator",
              h.uid,
              "p/q/v",
              std::format(
                  "{:.3e}",
                  std::max({std::abs(dp) / s, std::abs(dq) / s, std::abs(dv)})),
              std::format("V5: unit {} at the hand-off: ΔP = {:.3e} p.u., ΔQ "
                          "= {:.3e} p.u., ΔV = {:.3e} p.u. (tolerance {:g} "
                          "p.u. on {:g} MVA)",
                          h.uid,
                          dp / s,
                          dq / s,
                          dv,
                          c.tol.handoff_tol_pu,
                          s));
    }
  }
}
/// Where an effective inertia value came from, for the V3 message:
/// "" when unset, "generator" when inherited from the Generator, else
/// "inertia_provision".
[[nodiscard]] constexpr std::string_view inertia_value_source(
    bool present, bool inherited) noexcept
{
  if (!present) {
    return "";
  }
  return inherited ? "generator" : "inertia_provision";
}

}  // namespace

std::string machine_table_sha256(const CoherenceSide& side)
{
  std::vector<const MachineRow*> rows;
  rows.reserve(side.machines.size());
  for (const auto& m : side.machines) {
    rows.push_back(&m);
  }
  std::ranges::sort(rows, {}, &MachineRow::uid);
  const auto num = [](double v)
  { return std::format("{:.9e}", v == 0.0 ? 0.0 : v); };
  std::string text = "gtopt-machines-v1\n";
  for (const auto* m : rows) {
    text += std::format("{} {} {} {} {} {} {} {} {}\n",
                        m->uid,
                        num(m->pmin),
                        num(m->pmax),
                        num(m->qmin),
                        num(m->qmax),
                        num(m->vset),
                        num(m->h),
                        num(m->mbase),
                        m->units);
  }
  return sha256_hex(text);
}

bool same_value(double a, double b, const CoherenceTolerances& tol) noexcept
{
  if (std::isnan(a) || std::isnan(b)) {
    return std::isnan(a) && std::isnan(b);
  }
  if (a == b) {
    return true;  // equal infinities too
  }
  const double scale = std::max(std::abs(a), std::abs(b));
  return std::abs(a - b) <= std::max(tol.abs_tol, tol.rel_tol * scale);
}

const CheckRegistry<CoherenceCase>& coherence_registry()
{
  static const auto registry = []
  {
    CheckRegistry<CoherenceCase> r;
    r.add(
        std::string {k_family_v1},
        [](ValidationResult& res, const CoherenceCase& c)
        {
          coh_v1_network(res, c);
          coh_v1_more(res, c);
        },
        CheckCost::cheap,
        "V1: the same line and bus parameters in physical units");
    r.add(std::string {k_family_v2},
          coh_v2_topology,
          CheckCost::cheap,
          "V2: the same buses, lines, islands and slack buses");
    r.add(
        std::string {k_family_v3},
        [](ValidationResult& res, const CoherenceCase& c)
        {
          coh_v3_machines(res, c);
          coh_v3_more(res, c);
        },
        CheckCost::cheap,
        "V3: mbase / H from one source, status and dynamic models");
    r.add(
        std::string {k_family_v4},
        [](ValidationResult& res, const CoherenceCase& c)
        {
          coh_v4_operating_point(res, c);
          coh_v4_zip(res, c);
          coh_v4_more(res, c);
        },
        CheckCost::cheap,
        "V4: unit and demand P, the AC − DC losses, the ZIP load model");
    r.add(
        std::string {k_family_v5},
        [](ValidationResult& res, const CoherenceCase& c)
        {
          coh_v5_qv(res, c);
          coh_v5_handoff(res, c);
        },
        CheckCost::cheap,
        "V5: vset and the Q limits");
    return r;
  }();
  return registry;
}

ValidationResult validate_coherence(CoherenceCase& c,
                                    const CheckRunOptions& opts)
{
  return run_checks(coherence_registry(), c, opts);
}

CoherenceSide gtopt_side(const SystemLP& system,
                         const StageLP& stage,
                         double pu_base_mva)
{
  CoherenceSide side {
      .label = "gtopt",
      .network = acpf::network_rows(system, stage, pu_base_mva),
  };
  for (const auto& bus : system.elements<BusLP>()) {
    if (bus.is_active(stage) && bus.reference_theta().has_value()) {
      side.slack_buses.push_back(bus.uid());
    }
  }
  // an island without a declared reference: gtopt pins its first bus
  // (collection order, `fix_stage_islands`)
  {
    const auto islands = coh_islands(side);
    std::map<Uid, int> size;
    std::set<Uid> referenced;
    for (const auto& [bus, isl] : islands) {
      ++size[isl];
    }
    for (const auto s : side.slack_buses) {
      if (const auto it = islands.find(s); it != islands.end()) {
        referenced.insert(it->second);
      }
    }
    for (const auto& bus : system.elements<BusLP>()) {
      const auto it = islands.find(bus.uid());
      if (it == islands.end() || size[it->second] < 2
          || referenced.contains(it->second))
      {
        continue;
      }
      referenced.insert(it->second);
      side.slack_buses.push_back(bus.uid());
      side.implicit_reference_buses.push_back(bus.uid());
    }
  }
  const auto& buses = system.elements<BusLP>();
  const auto bus_uid = [&](const SingleId& id) -> Uid
  {
    if (const auto* u = std::get_if<Uid>(&id)) {
      return *u;
    }
    const auto& name = std::get<Name>(id);
    for (const auto& b : buses) {
      if (b.bus().name == name) {
        return b.uid();
      }
    }
    return Uid {unknown_uid};
  };
  // lines out of plain KVL: the planning's own classification
  const auto& opts = system.options();
  for (const auto& line : system.elements<LineLP>()) {
    const auto xs = line.param_reactance(stage.uid());
    if (!line.is_active(stage) || !xs.has_value()) {
      continue;
    }
    const auto kind = line.kvl_kind(stage.uid(), opts);
    if (kind == LineKvlKind::ac) {
      continue;
    }
    side.kvl_reclassified.push_back({
        .uid = line.uid(),
        .kind = kind == LineKvlKind::dc ? "dc" : "tie",
        .x_ohm = *xs,
        .kv = line.param_voltage(stage.uid()).value_or(0.0),
    });
  }
  // line data outside the rows: rating, voltage, R, angle cap, shift
  side.base_mva_declared = opts.model_options().ac_check_base_mva.has_value();
  side.effective_base_mva = pu_base_mva;
  const auto& blocks = stage.blocks();
  const bool any_losses = opts.line_losses_mode() != LineLossesMode::none;
  for (const auto& line : system.elements<LineLP>()) {
    if (!line.is_active(stage)) {
      continue;
    }
    LineData d {
        .uid = line.uid(),
        .kv = line.param_voltage(stage.uid()).value_or(k_nan),
        .r = line.param_resistance(stage.uid()).value_or(k_nan),
        .angle_max_deg = line.line().angle_max_deg.value_or(k_nan),
        .shift_deg = line.param_phase_shift_deg(stage.uid()).value_or(k_nan),
    };
    if (!blocks.empty()) {
      const auto b = blocks.front().uid();
      const auto ab = line.param_tmax_ab(stage.uid(), b);
      const auto ba = line.param_tmax_ba(stage.uid(), b);
      if (ab || ba) {
        d.rating_mw = std::max(ab.value_or(0.0), ba.value_or(0.0));
      }
    }
    d.losses = any_losses && d.r > 0.0;
    side.lines.push_back(d);
  }
  std::map<Uid, std::size_t> by_uid;
  std::map<Name, std::size_t> by_name;
  std::map<Uid, const GeneratorLP*> gen_lp_by_uid;
  std::map<Name, const GeneratorLP*> gen_lp_by_name;
  for (const auto& g : system.elements<GeneratorLP>()) {
    if (!g.is_active(stage)) {
      continue;
    }
    const auto& gen = g.generator();
    by_uid[g.uid()] = side.machines.size();
    by_name[gen.name] = side.machines.size();
    gen_lp_by_uid[g.uid()] = &g;
    gen_lp_by_name[gen.name] = &g;
    side.machines.push_back({
        .uid = g.uid(),
        .bus = bus_uid(gen.bus),
        .vset = gen.vset.value_or(k_nan),
        .qmin = gen.qmin.value_or(k_nan),
        .qmax = gen.qmax.value_or(k_nan),
    });
    if (!blocks.empty()) {
      const auto b = blocks.front().uid();
      side.machines.back().pmin = g.param_pmin(stage.uid(), b).value_or(k_nan);
      side.machines.back().pmax = g.param_pmax(stage.uid(), b).value_or(k_nan);
    }
  }
  side.element_counts["generator"] = static_cast<int>(side.machines.size());
  int demands = 0;
  for (const auto& d : system.elements<DemandLP>()) {
    if (!d.is_active(stage)) {
      continue;
    }
    ++demands;
    // the ZIP load model of the stability hand-off (Demand.zip)
    if (const auto& zip = d.demand().zip) {
      side.zips.push_back({
          .uid = d.uid(),
          .pz = zip->pz,
          .pi = zip->pi,
          .pp = zip->pp,
          .qz = zip->qz,
          .qi = zip->qi,
          .qp = zip->qp,
      });
    }
  }
  side.element_counts["demand"] = demands;
  for (const auto& ip : system.elements<InertiaProvisionLP>()) {
    const auto& p = ip.inertia_provision();
    const auto* u = std::get_if<Uid>(&p.generator);
    const auto it = u != nullptr ? by_uid.find(*u) : by_uid.end();
    const auto jt = u == nullptr ? by_name.find(std::get<Name>(p.generator))
                                 : by_name.end();
    std::size_t m = side.machines.size();
    if (it != by_uid.end()) {
      m = it->second;
    } else if (jt != by_name.end()) {
      m = jt->second;
    }
    if (m < side.machines.size()) {
      // the effective values: a provision field, else the Generator's
      // (the unit's source of truth); the source is reported so the V3
      // message can name it (direct vs inherited)
      const auto* gl = it != by_uid.end() ? gen_lp_by_uid[it->first]
                                          : gen_lp_by_name[jt->first];
      const auto eff = effective_inertia(p, gl->generator());
      side.machines[m].mbase = eff.rated_power.value_or(k_nan);
      side.machines[m].h = eff.inertia_constant.value_or(k_nan);
      side.machines[m].mbase_source =
          inertia_value_source(eff.rated_power.has_value(), eff.inherited_s);
      side.machines[m].h_source = inertia_value_source(
          eff.inertia_constant.has_value(), eff.inherited_h);
    }
  }
  return side;
}

}  // namespace gtopt::coherence
