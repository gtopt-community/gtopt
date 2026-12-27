/**
 * @file      cut_audit_lp.cpp
 * @brief     LP-side hooks of the auditable cut files
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <chrono>
#include <cstdlib>
#include <format>
#include <map>
#include <set>
#include <sstream>
#include <unordered_map>

#include <gtopt/annual_discount_rate.hpp>
#include <gtopt/atomic_file.hpp>
#include <gtopt/build_info.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/case_credential.hpp>
#include <gtopt/cut_audit_lp.hpp>
#include <gtopt/future_cost_lp.hpp>
#include <gtopt/label_maker.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_cut_store.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/sha256.hpp>
#include <gtopt/sparse_col.hpp>

namespace gtopt::cuts
{

namespace
{

[[nodiscard]] std::string utc_now()
{
  return std::format("{:%Y-%m-%dT%H:%M:%SZ}",
                     std::chrono::floor<std::chrono::seconds>(
                         std::chrono::system_clock::now()));
}

[[nodiscard]] double effective_discount_rate(const PlanningLP& planning_lp)
{
  return effective_annual_discount_rate(planning_lp.planning().simulation,
                                        planning_lp.options());
}

/// (class, uid) → element name for the state-capable classes.
using NameMap = std::map<std::pair<std::string, int>, std::string>;

template<typename Array>
void add_names(NameMap& m, std::string_view cls, const Array& arr)
{
  for (const auto& e : arr) {
    m.emplace(std::pair {std::string {cls}, static_cast<int>(e.uid)}, e.name);
  }
}

[[nodiscard]] NameMap element_names(const PlanningLP& planning_lp)
{
  const auto& sys = planning_lp.planning().system;
  NameMap m;
  add_names(m, "VolumeRight", sys.volume_right_array);
  add_names(m, "Reservoir", sys.reservoir_array);
  add_names(m, "Battery", sys.battery_array);
  add_names(m, "Junction", sys.junction_array);
  add_names(m, "LngTerminal", sys.lng_terminal_array);
  return m;
}

[[nodiscard]] std::expected<void, std::string> write_text(
    const std::filesystem::path& p, std::string_view text)
{
  return write_file_atomic(p, text);
}

/// Phase table of a run: (uid, start / end hours, stage count) and the
/// present-value factor the cost after each phase end carries, as gtopt
/// applies it (`StageLP::discount_factor` = annual factor × the stage's own
/// `discount_factor`): the annual factor at the end times the override of
/// the first stage after the phase (of the phase's last stage at the
/// horizon end).  The same table feeds the run manifest (source side of a
/// later splice) and the splice target, so a same-case splice is the
/// identity.  `discount_factor_last` uses the override of
/// the phase's own last stage instead: the rule a target applies at its
/// horizon end, so a case truncated at a phase boundary that loads its
/// own phase cuts as the boundary is the identity too.
struct PhaseTable
{
  std::vector<CutPhaseInfo> phases {};
  std::map<int, double> override_end {};
  bool stage_discount_overrides {false};
};

[[nodiscard]] PhaseTable phase_table_of(const SimulationLP& sim, double rate)
{
  PhaseTable out;
  // `Stage::discount_factor` defaults to 1 (always present): only a
  // factor != 1 is an override (same rule as gtopt_cuts.converter).
  for (const auto& st : sim.stages()) {
    if (st.stage().discount_factor.value_or(1.0) != 1.0) {
      out.stage_discount_overrides = true;
    }
  }
  const auto& phases = sim.phases();
  for (std::size_t k = 0; k < phases.size(); ++k) {
    const auto& phase = phases[k];
    if (phase.stages().empty()) {
      continue;
    }
    const auto& first = phase.stages().front();
    const auto& last = phase.stages().back();
    const double end = last.timeinit() + last.duration();
    double override_end = last.stage().discount_factor.value_or(1.0);
    for (std::size_t n = k + 1; n < phases.size(); ++n) {
      if (!phases[n].stages().empty()) {
        override_end =
            phases[n].stages().front().stage().discount_factor.value_or(1.0);
        break;
      }
    }
    const auto uid = static_cast<int>(phase.uid());
    out.override_end[uid] = override_end;
    const double annual_end = discount_factor_at(rate, end);
    out.phases.push_back(CutPhaseInfo {
        .uid = uid,
        .start_hours = first.timeinit(),
        .end_hours = end,
        .num_stages = static_cast<int>(phase.stages().size()),
        .discount_factor_end = annual_end * override_end,
        .discount_factor_last =
            annual_end * last.stage().discount_factor.value_or(1.0),
    });
  }
  return out;
}

}  // namespace

SpliceTarget splice_target_of(const PlanningLP& planning_lp)
{
  SpliceTarget t;
  const auto& sim = planning_lp.simulation();
  if (!sim.stages().empty()) {
    const auto& last = sim.stages().back();
    t.horizon_hours = last.timeinit() + last.duration();
  }
  t.annual_discount_rate = effective_discount_rate(planning_lp);
  auto table = phase_table_of(sim, t.annual_discount_rate);
  t.phases = std::move(table.phases);
  t.phase_discount_override = std::move(table.override_end);
  t.stage_discount_overrides = table.stage_discount_overrides;
  if (!sim.stages().empty()) {
    t.boundary_discount_override =
        sim.stages().back().stage().discount_factor.value_or(1.0);
  }
  for (const auto& scene : sim.scenes()) {
    t.scenes.push_back(CutSceneInfo {
        .uid = static_cast<int>(scene.uid()),
        .probability = scene.probability_factor(),
    });
  }
  const auto& sys = planning_lp.planning().system;
  const auto add = [&](std::string_view cls, const auto& arr)
  {
    for (const auto& e : arr) {
      t.elements.push_back(SpliceTarget::Element {
          .cls = std::string {cls},
          .name = e.name,
          .uid = static_cast<int>(e.uid),
      });
    }
  };
  // Lookup priority mirrors the boundary loader's name map (a later class
  // overwrote an earlier one there: VolumeRight > Reservoir > Battery >
  // Junction).
  add("VolumeRight", sys.volume_right_array);
  add("Reservoir", sys.reservoir_array);
  add("Battery", sys.battery_array);
  add("Junction", sys.junction_array);
  return t;
}

void fill_run_context(const PlanningLP& planning_lp,
                      CutManifest& m,
                      std::string_view method)
{
  const auto bi = build_info();
  m.tool = "gtopt";
  m.version = std::string {bi.version};
  m.git_sha = std::string {bi.git_revision};
  m.run_id = active_manifest_id();
  m.created_at = utc_now();
  m.method = std::string {method};

  const auto& planning = planning_lp.planning();
  m.case_name = planning.system.name;
  const auto& rm = RunManifest::instance();
  if (rm.enabled()) {
    m.case_hash = rm.model_input_hash();
    m.options_sha256 = rm.options_sha256();
    for (const auto& e : rm.entries()) {
      if (e.role == manifest_role::planning_json && m.planning_sha256.empty()) {
        m.planning_sha256 = e.sha256;
      }
    }
  }

  const auto& sim = planning_lp.simulation();
  const double rate = effective_discount_rate(planning_lp);
  m.annual_discount_rate = rate;
  m.num_stages = static_cast<int>(sim.stages().size());
  m.num_phases = static_cast<int>(sim.phases().size());
  if (!sim.stages().empty()) {
    const auto& last = sim.stages().back();
    m.horizon_hours = last.timeinit() + last.duration();
  }
  auto table = phase_table_of(sim, rate);
  if (table.stage_discount_overrides) {
    m.stage_discount_overrides = true;
  }
  m.phases = std::move(table.phases);
  m.representative_hours = m.horizon_hours;
  m.scale_objective = planning_lp.options().scale_objective();
  m.scenes.clear();
  for (const auto& scene : sim.scenes()) {
    m.scenes.push_back(CutSceneInfo {
        .uid = static_cast<int>(scene.uid()),
        .probability = scene.probability_factor(),
    });
  }
}

CutTable stored_cuts_to_table(std::span<const StoredCut> cuts,
                              const PlanningLP& planning_lp,
                              std::vector<CutStateInfo>& states,
                              std::size_t& skipped)
{
  const auto& sim = planning_lp.simulation();
  const auto names = element_names(planning_lp);
  const LabelMaker labels {LpNamesLevel::all};

  struct ColInfo
  {
    std::string header;
    std::string cls;
    std::string name;
    int uid {};
    std::string attribute;
    StatePhaseInfo phase;
    bool alpha {false};
  };
  // phase uid → (col → info)
  std::map<int, std::unordered_map<ColIndex, ColInfo>> phase_cols;
  std::map<int, PhaseIndex> phase_index_of;
  for (auto&& [pi, phase] : enumerate<PhaseIndex>(sim.phases())) {
    const int puid = static_cast<int>(phase.uid());
    phase_index_of[puid] = pi;
    auto& cols = phase_cols[puid];
    for (const auto& [key, svar] : sim.state_variables(first_scene_index(), pi))
    {
      ColInfo ci;
      ci.cls = std::string {std::string_view {key.class_name}};
      ci.uid = static_cast<int>(key.uid);
      ci.attribute = std::string {key.col_name};
      ci.alpha = ci.cls == sddp_alpha_class_name;
      const auto it = names.find({ci.cls, ci.uid});
      ci.name = it != names.end() ? it->second : std::format("uid{}", ci.uid);
      ci.header =
          StateKey {.cls = ci.cls, .name = ci.name, .attribute = ci.attribute}
              .header();
      ci.phase = StatePhaseInfo {
          .phase_uid = puid,
          .stage_uid = static_cast<int>(key.stage_uid),
          .lp_name = labels.make_col_label(SparseCol {
              .class_name = key.class_name.full_name(),
              .variable_name = key.col_name,
              .variable_uid = key.uid,
              .context = svar.context(),
          }),
          .var_scale = svar.var_scale(),
      };
      cols.try_emplace(svar.col(), std::move(ci));
    }
  }

  CutTable t;
  t.has_phase = true;
  t.has_iteration = true;
  t.has_scene = true;
  std::map<std::string, std::size_t> header_index;
  std::map<std::string, CutStateInfo> state_info;
  struct Pending
  {
    CutRow row;
    std::vector<std::pair<std::size_t, double>> coeffs;
  };
  std::vector<Pending> pending;
  // Written at UNIT probability (`probability_folded = false`): a scene's
  // cut carries its probability p_s (the LP weighs its costs by p_s), so
  // rhs and coefficients are divided by it; the reader multiplies by the
  // probability the scene has in its own run.
  std::map<int, double> scene_prob;
  for (const auto& scene : sim.scenes()) {
    scene_prob[static_cast<int>(scene.uid())] = scene.probability_factor();
  }
  for (const auto& cut : cuts) {
    if (cut.type != CutType::Optimality) {
      ++skipped;
      continue;
    }
    const int puid = static_cast<int>(cut.phase_uid);
    const auto pit = phase_cols.find(puid);
    if (pit == phase_cols.end()) {
      ++skipped;
      continue;
    }
    double alpha = 0.0;
    int nalpha = 0;
    for (const auto& [col, coeff] : cut.coefficients) {
      const auto it = pit->second.find(col);
      if (it != pit->second.end() && it->second.alpha) {
        alpha = coeff;
        ++nalpha;
      }
    }
    if (nalpha != 1 || alpha == 0.0) {
      ++skipped;
      continue;
    }
    if (const auto sp = scene_prob.find(static_cast<int>(cut.scene_uid));
        sp != scene_prob.end() && sp->second > 0.0)
    {
      alpha *= sp->second;
    }
    Pending p;
    p.row.phase = puid;
    p.row.iteration = static_cast<int>(uid_of(cut.iteration_index));
    p.row.scene = static_cast<int>(cut.scene_uid);
    p.row.rhs = cut.rhs / alpha;
    bool ok = true;
    for (const auto& [col, coeff] : cut.coefficients) {
      const auto it = pit->second.find(col);
      if (it == pit->second.end()) {
        ok = false;
        break;
      }
      if (it->second.alpha) {
        continue;
      }
      const auto& ci = it->second;
      auto [hit, inserted] =
          header_index.try_emplace(ci.header, header_index.size());
      if (inserted) {
        CutStateInfo si;
        si.header = ci.header;
        si.cls = ci.cls;
        si.name = ci.name;
        si.uid = ci.uid;
        si.attribute = ci.attribute;
        si.unit = std::string {state_unit(ci.cls, ci.attribute)};
        si.coefficient_unit = si.unit == "unknown"
            ? std::string {"unknown"}
            : std::format("USD/{}", si.unit);
        si.meaning = state_meaning(si);
        state_info.emplace(ci.header, std::move(si));
      }
      auto& phases = state_info[ci.header].phases;
      if (std::ranges::none_of(phases,
                               [&](const StatePhaseInfo& sp)
                               { return sp.phase_uid == puid; }))
      {
        phases.push_back(ci.phase);
      }
      // file convention: α ≥ rhs + Σ coef·x  ⇔  α − Σ coef·x ≥ rhs
      p.coeffs.emplace_back(hit->second, -coeff / alpha);
    }
    if (!ok) {
      ++skipped;
      continue;
    }
    pending.push_back(std::move(p));
  }
  t.states.resize(header_index.size());
  for (const auto& [h, i] : header_index) {
    t.states[i] = h;
  }
  for (auto& p : pending) {
    p.row.coeffs.assign(t.states.size(), 0.0);
    for (const auto& [i, v] : p.coeffs) {
      p.row.coeffs[i] += v;
    }
    t.rows.push_back(std::move(p.row));
  }
  states.clear();
  for (const auto& h : t.states) {
    states.push_back(state_info[h]);
  }
  return t;
}

CutManifest build_cut_manifest(std::span<const StoredCut> cuts,
                               const PlanningLP& planning_lp,
                               const std::filesystem::path& payload_path,
                               std::string_view method,
                               CutTable& table,
                               std::size_t& skipped)
{
  CutManifest m;
  table = stored_cuts_to_table(cuts, planning_lp, m.states, skipped);
  fill_run_context(planning_lp, m, method);
  m.origin = "gtopt";
  m.status = "uncertified";
  m.payload_file = payload_path.filename().string();
  m.payload_sha256 = payload_sha256(table);
  m.num_cuts = table.rows.size();
  m.cut_layout = "per_scene";
  m.probability_folded = false;  // rows at unit probability
  m.lineage = CutLineage::instance().lineage_for(payload_path);
  return m;
}

std::string parquet_cut_manifest_json(std::span<const StoredCut> cuts,
                                      const PlanningLP& planning_lp,
                                      const std::filesystem::path& parquet_path,
                                      std::string_view method)
{
  CutTable table;
  std::size_t skipped = 0;
  const auto m = build_cut_manifest(
      cuts, planning_lp, parquet_path, method, table, skipped);
  return manifest_to_json(m);
}

std::expected<std::string, Error> export_text_cuts(
    std::span<const StoredCut> cuts,
    const PlanningLP& planning_lp,
    const std::filesystem::path& csv_path,
    std::string_view method)
{
  if (auto err = multi_scenario_cut_save_error(planning_lp.simulation(),
                                               csv_path.string()))
  {
    return std::unexpected(std::move(*err));
  }
  std::size_t skipped = 0;
  CutTable table;
  auto m =
      build_cut_manifest(cuts, planning_lp, csv_path, method, table, skipped);
  const auto csv = write_cut_csv(table);
  m.file_sha256 = sha256_hex(csv);
  if (auto r = write_text(csv_path, csv); !r) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message = r.error(),
    });
  }
  const auto json = manifest_to_json(m);
  if (auto r = write_text(manifest_path_for(csv_path), json); !r) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message = r.error(),
    });
  }
  auto msha = sha256_hex(json);
  CutLineage::instance().add_written(csv_path,
                                     CutLineageEntry {
                                         .role = "earlier_output",
                                         .manifest_sha256 = msha,
                                         .path = csv_path.string(),
                                         .origin = "gtopt",
                                     });
  SPDLOG_INFO(
      "Cuts: wrote {} text cuts to {} (+ manifest, payload {}){}",
      table.rows.size(),
      csv_path.string(),
      m.payload_sha256.substr(0, 12),
      skipped > 0
          ? std::format(", {} cut(s) without a single alpha skipped", skipped)
          : std::string {});
  return msha;
}

namespace
{

[[nodiscard]] Error input_error(std::string msg)
{
  return Error {
      .code = ErrorCode::InvalidInput,
      .message = std::move(msg),
  };
}

/// Trusted cut keys: `cut_trust_dir`, else `$GTOPT_CUT_TRUST_DIR`, else
/// the system directory.
[[nodiscard]] std::expected<std::vector<MinisignPublicKey>, std::string>
trusted_cut_keys(const IntegrityOptions& integrity)
{
  std::string trust_dir = integrity.cut_trust_dir.value_or("");
  if (trust_dir.empty()) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe)
    if (const char* env = std::getenv(std::string {trust_dir_env}.c_str());
        env != nullptr)
    {
      trust_dir = env;
    } else {
      trust_dir = std::string {default_trust_dir};
    }
  }
  return load_trusted_cut_keys(trust_dir);
}

struct LoadAudit
{
  std::optional<CutManifest> manifest {};
  std::string manifest_sha {};
  /// Payload SHA-256 from the verification report (empty under `off`).
  std::string payload_sha {};
};

/// Verify a cut file for loading (`role` = boundary | hot_start); an
/// error only under `strict` for an untrusted file.
[[nodiscard]] std::expected<LoadAudit, Error> audit_for_load(
    const PlanningLP& planning_lp,
    const std::string& path,
    CutVerifyMode mode,
    std::string_view role,
    std::string_view option_name)
{
  const auto& integrity = planning_lp.planning().options.integrity_options;
  const bool strict = mode == CutVerifyMode::strict;
  LoadAudit out;
  if (mode == CutVerifyMode::off) {
    if (auto c = read_cut_file(path); c && c->manifest_text) {
      if (auto m = parse_manifest(*c->manifest_text)) {
        out.manifest = *m;
        out.manifest_sha = sha256_hex(*c->manifest_text);
      }
    }
    return out;
  }
  auto keys = trusted_cut_keys(integrity);
  if (!keys) {
    if (strict) {
      return std::unexpected(input_error(keys.error()));
    }
    SPDLOG_WARN("Cuts: {}", keys.error());
    keys = std::vector<MinisignPublicKey> {};
  }
  const auto case_hash = RunManifest::instance().enabled()
      ? RunManifest::instance().model_input_hash()
      : std::string {};
  const auto report = verify_cut_file(path, *keys, case_hash);
  CutLineage::instance().add_audit_record(
      std::format("{{\"kind\": \"verify\", \"role\": \"{}\", "
                  "\"mode\": \"{}\", \"report\": {}}}",
                  role,
                  cut_verify_mode_name(mode),
                  report.to_json()));
  out.manifest = report.manifest;
  out.manifest_sha = report.manifest_sha256;
  out.payload_sha = report.payload_sha256;
  for (const auto& n : report.notes) {
    SPDLOG_INFO("Cuts: {}: {}", path, n);
  }
  if (report.trusted()) {
    SPDLOG_INFO("Cuts: {} verified ({}, signed by {}, origin {}, status {})",
                path,
                cut_file_format_name(report.format),
                report.key_id,
                out.manifest ? out.manifest->origin : "",
                out.manifest ? out.manifest->status : "");
    return out;
  }
  std::string probs;
  for (const auto& p : report.problems) {
    probs += (probs.empty() ? "" : "; ") + p;
  }
  if (strict) {
    return std::unexpected(
        input_error(std::format("{}=strict refuses {} cuts {}: {}",
                                option_name,
                                role == "hot_start" ? "hot-start" : "boundary",
                                path,
                                probs)));
  }
  SPDLOG_WARN(
      "Cuts: {} is not trusted ({}=warn): {}", path, option_name, probs);
  return out;
}

/// Manifest of a spliced copy: origin transform, the parent and the
/// operations, the states re-described in the target's units.
[[nodiscard]] CutManifest transformed_manifest(
    const std::optional<CutManifest>& manifest,
    const std::string& manifest_sha,
    const std::string& source_path,
    const std::filesystem::path& out,
    const CutTable& spliced,
    const SplicePlan& plan,
    const SpliceTarget& target,
    const std::string& ops)
{
  CutManifest tm = manifest.value_or(CutManifest {});
  tm.origin = "transform";
  // The splice writes unit-probability rows: the source weight (if
  // folded) was divided out, so a later splice must not divide again.
  tm.probability_folded = false;
  tm.status = "uncertified";
  tm.payload_file = out.filename().string();
  tm.payload_sha256 = payload_sha256(spliced);
  tm.file_sha256.clear();
  tm.num_cuts = spliced.rows.size();
  tm.parent_manifest_sha256 = manifest_sha;
  tm.operations_json = ops;
  tm.certification_level.clear();
  tm.certification_key_id.clear();
  tm.lineage = {CutLineageEntry {
      .role = "parent",
      .manifest_sha256 = manifest_sha,
      .path = source_path,
      .origin = manifest ? manifest->origin : std::string {"unknown"},
  }};
  tm.annual_discount_rate = target.annual_discount_rate;
  tm.horizon_hours = target.horizon_hours;
  if (plan.role == SpliceRole::boundary) {
    // the spliced cuts now sit at this run's boundary
    tm.representative_phase_uid.reset();
    tm.representative_hours = target.horizon_hours;
    tm.phases.clear();
  } else {
    tm.phases = target.phases;
    tm.num_phases = static_cast<int>(target.phases.size());
    // the phase table now holds the target's factors (stage overrides
    // included)
    tm.stage_discount_overrides = target.stage_discount_overrides;
  }
  tm.scenes = target.scenes;
  std::map<std::string, std::string> renamed;
  for (const auto& [a, b] : plan.renames) {
    renamed[a] = b;
  }
  std::vector<CutStateInfo> nstates;
  for (const auto& h : spliced.states) {
    CutStateInfo si;
    for (const auto& s : tm.states) {
      const auto it = renamed.find(s.header);
      if ((it != renamed.end() ? it->second : s.header) == h) {
        si = s;
      }
    }
    const auto k = parse_state_header(h);
    si.header = h;
    si.cls = k.cls.empty() ? si.cls : k.cls;
    si.name = k.name;
    si.attribute = k.attribute;
    si.unit = std::string {state_unit(si.cls, si.attribute)};
    si.scale = 1.0;
    si.coefficient_scale = 1.0;
    si.coefficient_unit = std::format(
        "{}/{}", tm.currency.empty() ? "USD" : tm.currency, si.unit);
    si.meaning = state_meaning(si);
    nstates.push_back(std::move(si));
  }
  tm.states = std::move(nstates);
  tm.rhs_scale = 1.0;
  return tm;
}

}  // namespace

std::expected<std::string, Error> prepare_boundary_cuts_file(
    const PlanningLP& planning_lp, const std::string& resolved_path)
{
  const auto& integrity = planning_lp.planning().options.integrity_options;
  const auto verify_mode = parse_cut_verify_mode(integrity.cut_verify.value_or(
      DefaultRef<std::string> {"integrity", "cut-verify"}));
  if (!verify_mode) {
    return std::unexpected(input_error(std::format(
        "integrity_options.cut_verify '{}': expected off, warn or strict",
        integrity.cut_verify.value_or(""))));
  }
  const auto fail = [&](std::string msg) -> std::expected<std::string, Error>
  { return std::unexpected(input_error(std::move(msg))); };

  // ── 1. verification ─────────────────────────────────────────────────
  auto audit = audit_for_load(
      planning_lp, resolved_path, *verify_mode, "boundary", "cut_verify");
  if (!audit) {
    return std::unexpected(std::move(audit.error()));
  }
  const auto& manifest = audit->manifest;
  const auto& manifest_sha = audit->manifest_sha;
  // The case credential may restrict the boundary cuts to a list.
  if (case_cred::CaseCredentialGuard::instance().active()) {
    std::string payload_sha = audit->payload_sha;
    if (payload_sha.empty()) {
      if (auto c = read_cut_file(resolved_path); c) {
        payload_sha = payload_sha256(c->table);
      }
    }
    if (auto cr = case_cred::CaseCredentialGuard::instance().check_cut(
            resolved_path, manifest_sha, payload_sha);
        !cr)
    {
      return fail(std::move(cr.error()));
    }
    // The state-variable units against the credential's.
    if (auto cr = case_cred::CaseCredentialGuard::instance().check_cut_units(
            resolved_path, manifest ? &manifest->states : nullptr);
        !cr)
    {
      return fail(std::move(cr.error()));
    }
  }
  if (manifest) {
    CutLineage::instance().add_loaded(CutLineageEntry {
        .role = "boundary",
        .manifest_sha256 = manifest_sha,
        .path = resolved_path,
        .origin = manifest->origin,
    });
  }

  // ── 2. splice ───────────────────────────────────────────────────────
  const auto* fc = active_future_cost(planning_lp);
  SpliceOverrides ov;
  SpliceMode mode = SpliceMode::automatic;
  if (fc != nullptr) {
    if (fc->cut_splice) {
      const auto m = parse_splice_mode(*fc->cut_splice);
      if (!m) {
        return fail(
            std::format("FutureCost.cut_splice '{}': expected auto or off",
                        *fc->cut_splice));
      }
      mode = *m;
    }
    ov.scale = fc->cut_scale;
    ov.phase_map = fc->cut_phase_map.value_or("");
    ov.state_map = fc->cut_state_map.value_or("");
    ov.source_discount_rate = fc->cut_source_discount_rate;
    ov.pv_offset_hours = fc->cut_pv_offset_hours;
    const auto ms = fc->cut_missing_state.value_or(
        DefaultRef<std::string> {"future-cost", "cut-missing-state"});
    if (ms != "drop" && ms != "fail") {
      return fail(std::format(
          "FutureCost.cut_missing_state '{}': expected drop or fail", ms));
    }
    ov.fail_on_missing_state = ms == "fail";
    const auto td = fc->cut_target_discount.value_or(
        DefaultRef<std::string> {"future-cost", "cut-target-discount"});
    const auto tdm = parse_target_discount_mode(td);
    if (!tdm) {
      return fail(std::format(
          "FutureCost.cut_target_discount '{}': expected stage or annual", td));
    }
    ov.target_stage_discount = *tdm;
  }
  const bool explicit_ops = ov.scale || !ov.phase_map.empty()
      || !ov.state_map.empty() || ov.source_discount_rate || ov.pv_offset_hours;

  const bool parquet = is_parquet_file(resolved_path);
  // Feasibility rows (no α) survive the splice only when the loader will
  // install them (`FutureCost.load_feasibility_cuts`).
  const bool keep_feas = fc != nullptr
      && fc->load_feasibility_cuts.value_or(
          DefaultRef<Bool> {"future-cost", "load-feasibility-cuts"});
  auto contents = read_cut_file(resolved_path, keep_feas);
  if (!contents) {
    if (parquet) {
      return fail(std::format("boundary cuts: {}", contents.error()));
    }
    // Leave malformed text files to the boundary loader's diagnostics.
    SPDLOG_WARN("Cuts: splice skipped: {}", contents.error());
    return resolved_path;
  }
  const auto& table = contents->table;
  if (!manifest && !explicit_ops && !table.has_phase) {
    if (mode == SpliceMode::automatic) {
      SPDLOG_WARN(
          "Cuts: {} has no manifest, so the automatic splice cannot run "
          "(missing: source discount rate, PV reference, representative "
          "date, units); the cuts are used as-is.  Pass "
          "cut_source_discount_rate / cut_pv_offset_hours / cut_scale, or "
          "set FutureCost.cut_splice = off to silence this",
          resolved_path);
    }
    return resolved_path;
  }

  const auto target = splice_target_of(planning_lp);
  auto plan =
      plan_splice(table, manifest ? &*manifest : nullptr, target, ov, mode);
  if (!plan) {
    return fail(
        std::format("boundary cuts {}: {}", resolved_path, plan.error()));
  }
  for (const auto& l : plan->log) {
    SPDLOG_INFO("Cuts splice: {}", l);
  }
  for (const auto& w : plan->warnings) {
    SPDLOG_WARN("Cuts splice: {}", w);
  }
  const auto ops = plan->operations_json();
  CutLineage::instance().add_audit_record(std::format(
      "{{\"kind\": \"splice\", \"role\": \"boundary\", \"path\": \"{}\", "
      "\"mode\": \"{}\", \"source_manifest_sha256\": \"{}\", "
      "\"operations\": {}}}",
      json_escape_string(resolved_path),
      mode == SpliceMode::automatic ? "auto" : "off",
      manifest_sha,
      ops));
  if (plan->identity()) {
    SPDLOG_INFO("Cuts splice: identity — {} used as-is", resolved_path);
    return resolved_path;
  }
  auto spliced = apply_splice(table, *plan);
  if (!spliced) {
    return fail(
        std::format("boundary cuts {}: {}", resolved_path, spliced.error()));
  }

  const auto out_dir = std::filesystem::path {std::string {
                           planning_lp.options().output_directory()}}
      / "cuts_audit";
  const auto stem = std::filesystem::path {resolved_path}.stem().string();
  const auto out = out_dir / std::format("{}.spliced.csv", stem);
  const auto csv = write_cut_csv(*spliced);
  auto tm = transformed_manifest(
      manifest, manifest_sha, resolved_path, out, *spliced, *plan, target, ops);
  tm.file_sha256 = sha256_hex(csv);

  if (auto r = write_text(out, csv); !r) {
    return fail(r.error());
  }
  if (auto r = write_text(manifest_path_for(out), manifest_to_json(tm)); !r) {
    return fail(r.error());
  }
  SPDLOG_INFO("Cuts splice: {} cuts of {} spliced into {} (payload {})",
              spliced->rows.size(),
              resolved_path,
              out.string(),
              tm.payload_sha256.substr(0, 12));
  return out.string();
}

std::expected<std::vector<StoredCut>, std::string> table_to_stored_cuts(
    const CutTable& t,
    const PlanningLP& planning_lp,
    std::vector<std::string>& warnings)
{
  if (!t.has_phase) {
    return std::unexpected(
        "hot-start cuts need a phase column (one cut set per phase)");
  }
  const auto& sim = planning_lp.simulation();
  const auto sharing = planning_lp.options().sddp_cut_sharing_mode_enum();
  if (sharing == CutSharingMode::markov) {
    return std::unexpected(
        "hot-start cuts from a certified file are not supported under "
        "cut_sharing_mode = markov (the alpha column of a cut depends on "
        "the Markov state); load the internal SDDP cut file instead");
  }
  const bool multicut = sharing == CutSharingMode::multicut;

  std::map<int, PhaseIndex> phase_index;
  for (auto&& [pi, phase] : enumerate<PhaseIndex>(sim.phases())) {
    phase_index.emplace(static_cast<int>(phase.uid()), pi);
  }
  std::map<int, SceneIndex> scene_index;
  for (auto&& [si, scene] : enumerate<SceneIndex>(sim.scenes())) {
    scene_index.emplace(static_cast<int>(scene.uid()), si);
  }
  // element name → (class, uid), in the boundary loader's lookup priority
  const auto target = splice_target_of(planning_lp);
  const auto element_uid =
      [&](const StateKey& k) -> std::optional<std::pair<std::string, int>>
  {
    for (const auto& e : target.elements) {
      if (e.name == k.name && (k.cls.empty() || k.cls == e.cls)) {
        return std::pair {e.cls, e.uid};
      }
    }
    return std::nullopt;
  };
  struct StateRef
  {
    std::string cls;
    std::string attribute;
    int uid {-1};
  };
  std::vector<std::optional<StateRef>> refs;
  refs.reserve(t.states.size());
  for (const auto& h : t.states) {
    const auto k = parse_state_header(h);
    if (auto e = element_uid(k)) {
      refs.emplace_back(StateRef {
          .cls = e->first,
          .attribute = k.attribute,
          .uid = e->second,
      });
    } else {
      refs.emplace_back(std::nullopt);
      warnings.push_back(std::format(
          "state '{}' has no element in this case: its coefficient is dropped",
          h));
    }
  }

  std::vector<StoredCut> out;
  out.reserve(t.rows.size());
  std::size_t no_phase = 0;
  std::size_t no_alpha = 0;
  std::size_t no_col = 0;
  std::size_t no_scene = 0;
  std::size_t bad_iteration = 0;
  int extra = 0;
  for (const auto& r : t.rows) {
    const auto pit = r.phase ? phase_index.find(*r.phase) : phase_index.end();
    if (pit == phase_index.end()) {
      ++no_phase;
      continue;
    }
    const auto pi = pit->second;
    // a row without a scene applies to every scene of this case
    std::vector<std::pair<SceneIndex, int>> dests;
    if (r.scene) {
      // A scene this case does not have: skip the row (counted, warned)
      // instead of installing it on scene 0 under a foreign uid.
      const auto sit = scene_index.find(*r.scene);
      if (sit == scene_index.end()) {
        ++no_scene;
        continue;
      }
      dests.emplace_back(sit->second, *r.scene);
    } else {
      for (const auto& [uid, si] : scene_index) {
        dests.emplace_back(si, uid);
      }
    }
    // Iterations are 1-based: a missing one reads as 1, a value < 1 is
    // clamped to 1 and reported (never silently).
    if (r.iteration.value_or(1) < 1) {
      ++bad_iteration;
    }
    // A feasibility row (`type = 1`) has no α: `0 >= rhs + coef . x`.
    const bool feas = r.type.value_or(0) == cut_row_feasibility;
    for (const auto& [si, scene_uid] : dests) {
      const auto alpha_uid =
          sddp_alpha_uid + (multicut ? static_cast<Uid>(to_size(si)) : Uid {0});
      const auto alpha_col = feas
          ? std::optional<ColIndex> {}
          : find_phase_state_col(sim,
                                 first_scene_index(),
                                 pi,
                                 sddp_alpha_class_name,
                                 alpha_uid,
                                 [](std::string_view c)
                                 { return c == sddp_alpha_col_name; });
      if (!feas && !alpha_col) {
        ++no_alpha;
        continue;
      }
      StoredCut cut;
      cut.type = feas ? CutType::Feasibility : CutType::Optimality;
      cut.phase_uid = make_uid<Phase>(pit->first);
      cut.scene_uid = make_uid<Scene>(scene_uid);
      cut.iteration_index =
          index_of(make_uid<Iteration>(std::max(r.iteration.value_or(1), 1)));
      // unique per row: a certified file may repeat (phase, scene, iter)
      cut.extra = extra++;
      cut.rhs = r.rhs;
      if (alpha_col) {
        cut.coefficients.emplace_back(*alpha_col, 1.0);
      }
      for (std::size_t k = 0; k < refs.size(); ++k) {
        const double c = k < r.coeffs.size() ? r.coeffs[k] : 0.0;
        const auto& oref = refs[k];
        if (c == 0.0 || !oref.has_value()) {
          continue;
        }
        const auto& ref = *oref;
        const auto col = find_phase_state_col(sim,
                                              first_scene_index(),
                                              pi,
                                              ref.cls,
                                              Uid {ref.uid},
                                              [&](std::string_view cn)
                                              { return cn == ref.attribute; });
        if (!col) {
          ++no_col;
          continue;
        }
        // file: alpha >= rhs + coef . x  <=>  alpha - coef . x >= rhs
        cut.coefficients.emplace_back(*col, -c);
      }
      // The table is at unit probability; a StoredCut is the LP row of
      // its scene, which weighs its costs by p_s: rhs and every non-α
      // coefficient times p_s (`save_cuts_parquet` divides it back out).
      if (const double p = sim.scenes()[si].probability_factor();
          !feas && p != 1.0)
      {
        cut.rhs *= p;
        for (auto& [col, coeff] : cut.coefficients) {
          if (!alpha_col || col != *alpha_col) {
            coeff *= p;
          }
        }
      }
      out.push_back(std::move(cut));
    }
  }
  if (no_phase > 0) {
    warnings.push_back(std::format(
        "{} cut(s) for a phase this case does not have were skipped",
        no_phase));
  }
  if (no_scene > 0) {
    warnings.push_back(std::format(
        "{} cut(s) for a scene this case does not have were skipped",
        no_scene));
  }
  if (bad_iteration > 0) {
    warnings.push_back(
        std::format("{} cut(s) with an iteration < 1 were read as iteration 1 "
                    "(iterations are 1-based)",
                    bad_iteration));
  }
  if (no_alpha > 0) {
    warnings.push_back(std::format(
        "{} cut(s) for a phase without a future-cost column (the last "
        "phase) were skipped",
        no_alpha));
  }
  if (no_col > 0) {
    warnings.push_back(std::format(
        "{} coefficient(s) without a state column in their phase were "
        "dropped",
        no_col));
  }
  return out;
}

std::expected<std::string, Error> prepare_hot_start_cuts_file(
    const PlanningLP& planning_lp, const std::string& resolved_path)
{
  const auto& integrity = planning_lp.planning().options.integrity_options;
  const auto fail = [&](std::string msg) -> std::expected<std::string, Error>
  { return std::unexpected(input_error(std::move(msg))); };

  const auto peek = peek_cut_file(resolved_path);
  if (!peek) {
    // missing / unreadable: the hot-start loader reports it
    return resolved_path;
  }
  if (peek->format == CutFileFormat::internal_parquet && !peek->has_manifest) {
    return resolved_path;  // the internal file as before
  }

  const auto verify_mode =
      parse_cut_verify_mode(integrity.hot_start_cut_verify.value_or(
          DefaultRef<std::string> {"integrity", "hot-start-cut-verify"}));
  if (!verify_mode) {
    return fail(std::format(
        "integrity_options.hot_start_cut_verify '{}': expected off, warn or "
        "strict",
        integrity.hot_start_cut_verify.value_or("")));
  }
  const auto splice_mode =
      parse_splice_mode(integrity.hot_start_cut_splice.value_or(
          DefaultRef<std::string> {"integrity", "hot-start-cut-splice"}));
  if (!splice_mode) {
    return fail(std::format(
        "integrity_options.hot_start_cut_splice '{}': expected auto or off",
        integrity.hot_start_cut_splice.value_or("")));
  }

  auto audit = audit_for_load(planning_lp,
                              resolved_path,
                              *verify_mode,
                              "hot_start",
                              "hot_start_cut_verify");
  if (!audit) {
    return std::unexpected(std::move(audit.error()));
  }
  const auto& manifest = audit->manifest;
  const auto& manifest_sha = audit->manifest_sha;
  // The state-variable units against the case credential's.
  if (auto cr = case_cred::CaseCredentialGuard::instance().check_cut_units(
          resolved_path, manifest ? &manifest->states : nullptr);
      !cr)
  {
    return fail(std::move(cr.error()));
  }
  if (manifest) {
    CutLineage::instance().add_loaded(CutLineageEntry {
        .role = "hot_start",
        .manifest_sha256 = manifest_sha,
        .path = resolved_path,
        .origin = manifest->origin,
    });
  }

  auto contents = read_cut_file(resolved_path);
  if (!contents) {
    return fail(std::format("hot-start cuts: {}", contents.error()));
  }
  SpliceOverrides ov;
  ov.phase_map = integrity.hot_start_cut_phase_map.value_or("");
  ov.state_map = integrity.hot_start_cut_state_map.value_or("");
  ov.source_discount_rate = integrity.hot_start_cut_source_discount_rate;
  ov.pv_offset_hours = integrity.hot_start_cut_pv_offset_hours;
  {
    const auto td = integrity.hot_start_cut_target_discount.value_or(
        DefaultRef<std::string> {"integrity", "hot-start-cut-target-discount"});
    const auto tdm = parse_target_discount_mode(td);
    if (!tdm) {
      return fail(std::format(
          "integrity_options.hot_start_cut_target_discount '{}': expected "
          "stage or annual",
          td));
    }
    ov.target_stage_discount = *tdm;
  }
  const auto target = splice_target_of(planning_lp);

  CutTable table = std::move(contents->table);
  std::string ops = "[]";
  std::optional<SplicePlan> plan;
  if (*splice_mode == SpliceMode::automatic && manifest) {
    auto p = plan_splice(table,
                         &*manifest,
                         target,
                         ov,
                         SpliceMode::automatic,
                         SpliceRole::hot_start);
    if (!p) {
      return fail(
          std::format("hot-start cuts {}: {}", resolved_path, p.error()));
    }
    plan = std::move(*p);
  } else if (!ov.phase_map.empty() || !ov.state_map.empty()) {
    // manual phase / state map only
    auto p = plan_splice(
        table, nullptr, target, ov, SpliceMode::off, SpliceRole::hot_start);
    if (!p) {
      return fail(
          std::format("hot-start cuts {}: {}", resolved_path, p.error()));
    }
    plan = std::move(*p);
  } else if (!manifest) {
    SPDLOG_WARN(
        "Cuts: hot-start file {} has no manifest; its cuts are converted "
        "as written (no present-value or unit adaptation)",
        resolved_path);
  }
  if (plan) {
    for (const auto& l : plan->log) {
      SPDLOG_INFO("Cuts hot-start splice: {}", l);
    }
    for (const auto& w : plan->warnings) {
      SPDLOG_WARN("Cuts hot-start splice: {}", w);
    }
    ops = plan->operations_json();
    CutLineage::instance().add_audit_record(std::format(
        "{{\"kind\": \"splice\", \"role\": \"hot_start\", \"path\": \"{}\", "
        "\"mode\": \"{}\", \"source_manifest_sha256\": \"{}\", "
        "\"operations\": {}}}",
        json_escape_string(resolved_path),
        *splice_mode == SpliceMode::automatic ? "auto" : "off",
        manifest_sha,
        ops));
  }
  const bool identity = !plan || plan->identity();
  if (contents->format == CutFileFormat::internal_parquet && identity) {
    SPDLOG_INFO("Cuts hot-start splice: identity — {} used as-is",
                resolved_path);
    return resolved_path;
  }
  if (!identity) {
    auto spliced = apply_splice(table, *plan);
    if (!spliced) {
      return fail(
          std::format("hot-start cuts {}: {}", resolved_path, spliced.error()));
    }
    table = std::move(*spliced);
  }

  std::vector<std::string> warnings;
  auto stored = table_to_stored_cuts(table, planning_lp, warnings);
  if (!stored) {
    return fail(
        std::format("hot-start cuts {}: {}", resolved_path, stored.error()));
  }
  for (const auto& w : warnings) {
    SPDLOG_WARN("Cuts hot-start: {}", w);
  }
  const auto out = std::filesystem::path {std::string {
                       planning_lp.options().output_directory()}}
      / "cuts_audit"
      / std::format("{}.hotstart.parquet",
                    std::filesystem::path {resolved_path}.stem().string());
  const auto tm = plan ? transformed_manifest(manifest,
                                              manifest_sha,
                                              resolved_path,
                                              out,
                                              table,
                                              *plan,
                                              target,
                                              ops)
                       : manifest.value_or(CutManifest {});
  const CutParquetWriteOptions extras {
      .manifest_json = manifest ? manifest_to_json(tm) : std::string {},
      .seal = nullptr,
  };
  if (auto r = save_cuts_parquet(
          *stored, planning_lp, out.string(), /*append_mode=*/false, extras);
      !r)
  {
    return std::unexpected(std::move(r.error()));
  }
  SPDLOG_INFO(
      "Cuts hot-start: {} cut(s) of {} ({}) converted into {} (payload {})",
      stored->size(),
      resolved_path,
      cut_file_format_name(contents->format),
      out.string(),
      payload_sha256(table).substr(0, 12));
  return out.string();
}

}  // namespace gtopt::cuts
