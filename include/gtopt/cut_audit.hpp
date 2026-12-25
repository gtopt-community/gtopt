/**
 * @file      cut_audit.hpp
 * @brief     Auditable text Benders cut files: payload canonicalization,
 *            provenance manifest, signature verification, splice transforms
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A cut file is three TEXT files (docs/cut-auditing.md):
 *
 *   <cuts>.csv                      the payload (boundary-cut CSV:
 *                                   `[phase,][iteration,]scene,rhs,<states>`)
 *   <cuts>.csv.manifest.json        provenance manifest (`gtopt-cuts-manifest`)
 *   <cuts>.csv.manifest.json.minisig  minisign Ed25519 signature of the
 *                                   manifest bytes (reuses `minisign.hpp`)
 *
 * The manifest pins the payload by the SHA-256 of its CANONICAL form
 * (`gtopt-cuts-payload/1`, specified in docs/cut-auditing.md and
 * implemented byte-for-byte by `scripts/gtopt_cuts/canonical.py`):
 *
 *   gtopt-cuts-payload/1\n
 *   states\t<state headers sorted bytewise, '\t'-joined>\n
 *   <one line per cut, the lines sorted bytewise>
 *
 * each cut line being `phase\tscene\titeration\trhs\t<coef per sorted state>`
 * (`-` for an absent integer column, numbers as `%.17g`, `-0` written `0`).
 * Coefficients are PHYSICAL: `α ≥ rhs + Σ coef·state` with the state in its
 * physical unit (hm³, MWh) and coef in $ per that unit.
 *
 * This header is free of LP types so the format, the canonical hash and
 * the splice arithmetic are unit-testable on their own; the LP-side hooks
 * live in `cut_audit_lp.hpp`.
 */

#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/arrow_types.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/minisign.hpp>
#include <gtopt/trusted_key_file.hpp>

namespace gtopt::cuts
{

inline constexpr std::string_view payload_spec = "gtopt-cuts-payload/1";
inline constexpr std::string_view manifest_format = "gtopt-cuts-manifest";
inline constexpr int manifest_format_version = 1;
inline constexpr std::string_view manifest_suffix = ".manifest.json";
inline constexpr std::string_view signature_suffix = ".minisig";

/// Default state attribute of a cut column (end-of-phase storage).
inline constexpr std::string_view default_state_attribute = "efin";

// ─── Payload ──────────────────────────────────────────────────────────────

/// Value of `CutRow::type` for a feasibility row (`CutType::Feasibility`).
inline constexpr int cut_row_feasibility = 1;

/// One cut row: `α ≥ rhs + Σ coeffs[i]·state[i]` (physical units).  A
/// feasibility row (`type = 1`) has no α: `0 ≥ rhs + Σ coeffs[i]·state[i]`,
/// i.e. the same row with the α term dropped.
struct CutRow
{
  std::optional<int> phase {};
  std::optional<int> iteration {};
  std::optional<int> scene {};
  /// `CutType` value (0 optimality, 1 feasibility); unset = optimality.
  std::optional<int> type {};
  double rhs {};
  std::vector<double> coeffs {};  ///< one per `CutTable::states`
};

/// A parsed text cut file.
struct CutTable
{
  bool has_phase {false};
  bool has_iteration {false};
  bool has_scene {true};
  /// The file carries a `type` column (optimality / feasibility rows).
  bool has_type {false};
  std::vector<std::string> states {};  ///< state column headers, file order
  std::vector<CutRow> rows {};
};

/// One `type` cell of a cut file: empty → unset (optimality),
/// `optimality` / `0` → 0, `feasibility` / `1` → 1; anything else is an
/// error.
[[nodiscard]] std::expected<std::optional<int>, std::string> parse_cut_row_type(
    std::string_view text);

/// Parse a cut CSV (structure read by `arrow::csv`, cells trimmed).  The
/// leading header columns among `phase`, `iteration`, `scene`, `type`,
/// `rhs` are metadata (`rhs` mandatory; `type` = `optimality` / `0` or
/// `feasibility` / `1`); every following column is a state.  Empty
/// cells read as 0.  Every row must have the header's field count.
/// Non-finite numbers are an error.
[[nodiscard]] std::expected<CutTable, std::string> parse_cut_csv(
    std::string_view text);

/// Read and parse a cut CSV file.
[[nodiscard]] std::expected<CutTable, std::string> read_cut_csv(
    const std::filesystem::path& path);

/// The cut CSV as a `CsvTable`: `[phase,][iteration,][scene,]rhs,
/// <states>`, numbers `canonical_number` (`%.17g`, round-trip exact),
/// rows in table order.
[[nodiscard]] CsvTable cut_csv_table(const CutTable& t);

/// Serialize as CSV through Arrow (`cut_csv_table(t).to_csv()`); state
/// headers with a comma or quote are quoted by Arrow.
[[nodiscard]] std::string write_cut_csv(const CutTable& t);

/// `%.17g` with `-0` normalised to `0` (the canonical number format).
[[nodiscard]] std::string canonical_number(double v);

/// The canonical payload text (see the file comment).
[[nodiscard]] std::string canonical_payload(const CutTable& t);

/// SHA-256 (hex) of `canonical_payload(t)`.
[[nodiscard]] std::string payload_sha256(const CutTable& t);

// ─── File formats (text CSV, certified Parquet, internal SDDP Parquet) ───

/// Tag of the certified Parquet layout (`gtopt.cut_format`).
inline constexpr std::string_view parquet_format_tag = "gtopt-cuts-parquet/1";
/// Key-value metadata keys of a Parquet cut file.
inline constexpr std::string_view kv_cut_format = "gtopt.cut_format";
inline constexpr std::string_view kv_cut_manifest = "gtopt.cut_manifest";
inline constexpr std::string_view kv_cut_signature =
    "gtopt.cut_manifest.minisig";

enum class CutFileFormat : std::uint8_t
{
  text,  ///< CSV + sidecar manifest / signature
  parquet,  ///< certified Parquet (`gtopt-cuts-parquet/1`)
  internal_parquet,  ///< SDDP cut file (typed coefficient schema v4; a
                     ///< flat CSV in a build without Arrow)
};

[[nodiscard]] std::string_view cut_file_format_name(CutFileFormat f);

/// True when the file starts with the Parquet magic `PAR1`.
[[nodiscard]] bool is_parquet_file(const std::filesystem::path& path);

/// Format of a cut file and whether a manifest travels with it (embedded
/// or sidecar), from the file header / schema only (no rows read).
struct CutFilePeek
{
  CutFileFormat format {CutFileFormat::text};
  bool has_manifest {false};
};

[[nodiscard]] std::expected<CutFilePeek, std::string> peek_cut_file(
    const std::filesystem::path& path);

/// A cut file of any format with its manifest and signature (embedded
/// metadata first, then the sidecars).
struct CutFileContents
{
  CutFileFormat format {CutFileFormat::text};
  CutTable table {};
  std::optional<std::string> manifest_text {};
  std::optional<std::string> signature_text {};
  bool manifest_embedded {false};
  bool signature_embedded {false};
};

/// Read a cut file, detecting the format (`PAR1` magic → Parquet, with the
/// certified or the internal schema; anything else → text CSV).  The
/// logical table of an internal SDDP file is derived through its manifest
/// state table (`internal_rows_to_table`), so such a file without a
/// manifest is an error.
///
/// @p keep_feasibility: also keep the feasibility rows of an internal SDDP
/// file (no α; `type = 1`, `has_type`), for the boundary-cut loader under
/// `FutureCost.load_feasibility_cuts`.  Default false: skipped, as before.
[[nodiscard]] std::expected<CutFileContents, std::string> read_cut_file(
    const std::filesystem::path& path, bool keep_feasibility = false);

/// @p t as an Arrow table, the certified-Parquet column layout:
/// `[phase,][iteration,][scene,]` int32 (null when unset), `rhs` and one
/// float64 column per state, file order.  No key-value metadata.
[[nodiscard]] std::expected<ArrowTable, std::string> cut_table_to_arrow(
    const CutTable& t);

/// Write @p t as certified Parquet with the manifest / signature bytes
/// (empty = absent) in the key-value metadata.  Written to a temporary
/// sibling and renamed into place.
[[nodiscard]] std::expected<void, std::string> write_cut_parquet(
    const std::filesystem::path& path,
    const CutTable& t,
    std::string_view manifest_text = {},
    std::string_view signature_text = {});

/// Write @p t in @p format (text: CSV + sidecars, parquet: embedded);
/// the manifest and signature bytes are copied unchanged, so a signature
/// stays valid across formats.  `internal_parquet` is not writable here.
[[nodiscard]] std::expected<void, std::string> write_cut_file(
    const std::filesystem::path& path,
    CutFileFormat format,
    const CutTable& t,
    std::string_view manifest_text = {},
    std::string_view signature_text = {});

/// One coefficient of an internal SDDP cut row.
struct InternalCoeff
{
  std::string cls;
  std::string var;
  int uid {};
  double val {};
};

/// One row of an internal SDDP cut file (typed schema v4).
struct InternalCutRow
{
  int type {};  ///< CutType (0 = optimality)
  int phase {};
  int scene {};
  int iteration {};
  double rhs {};
  std::vector<InternalCoeff> coeffs {};
};

// ─── State identity ───────────────────────────────────────────────────────

/// Semantic identity of a state column header: `Class:Name[:attribute]`
/// or a bare `Name` (class unknown, attribute `efin`).
struct StateKey
{
  std::string cls {};  ///< empty when the header carries no class
  std::string name {};
  std::string attribute {std::string {default_state_attribute}};

  /// `Class:Name` for the default attribute, `Class:Name:attr` otherwise;
  /// `Name` when the class is unknown.
  [[nodiscard]] std::string header() const;
};

[[nodiscard]] StateKey parse_state_header(std::string_view h);

/// Physical unit of a state attribute of an element class (`hm3`, `MWh`).
[[nodiscard]] std::string_view state_unit(std::string_view cls,
                                          std::string_view attribute);

/// Success when @p symbol is a valid unit expression of the strict SI
/// catalog (`share/gtopt/units_catalog.json`, symbols are
/// case-sensitive: `kWh`, never `KWh`).  `unknown` is accepted (a state
/// whose unit gtopt does not know, e.g. an LNG terminal).
[[nodiscard]] std::expected<void, std::string> validate_unit(
    std::string_view symbol);

/// Factor that converts a quantity in @p from to @p to (`x_to = x_from *
/// f`) through the strict unit catalog; an error for an unknown symbol, a
/// case variant (`KWh`) or incompatible dimensions (`USD` vs `CLP`).
[[nodiscard]] std::expected<double, std::string> unit_conversion(
    std::string_view from, std::string_view to);

/// Per-phase LP identity of a state column.
struct StatePhaseInfo
{
  int phase_uid {};
  int stage_uid {};  ///< the phase's last stage (the phase state)
  std::string lp_name {};  ///< LP column name as in LP dumps / write_lp
  double var_scale {1.0};  ///< physical = LP × var_scale
};

/// Manifest state-table entry.
struct CutStateInfo
{
  std::string header {};
  std::string cls {};
  std::string name {};
  int uid {-1};
  std::string attribute {std::string {default_state_attribute}};
  std::string unit {};  ///< state unit (hm3, MWh), catalog symbol
  double scale {1.0};  ///< state: physical = stored x scale
  std::string coefficient_unit {};  ///< e.g. "USD/hm3"
  double coefficient_scale {1.0};  ///< coefficient: physical = stored x scale
  std::string meaning {};
  std::string source_variable {};  ///< e.g. PLP plane variable (origin plp)
  std::vector<StatePhaseInfo> phases {};
};

/// Human-readable meaning of a coefficient (written into the manifest).
[[nodiscard]] std::string state_meaning(const CutStateInfo& s);

/// The logical payload of internal SDDP rows: every optimality row with
/// exactly one `Sddp`/`alpha` coefficient a != 0 and every other
/// coefficient in @p states (class, attribute = var, uid) becomes
/// `rhs / a`, `coef[header] += -val / a`; other rows are skipped (counted
/// in @p skipped).  Same arithmetic as `stored_cuts_to_table`, so the
/// canonical hash equals the text twin's.
///
/// @p keep_feasibility: also keep every feasibility row (no α) whose
/// coefficients all resolve, as `rhs`, `coef[header] += -val` with
/// `type = 1` (the optimality arithmetic at a = 1); the table then
/// `has_type`.
[[nodiscard]] CutTable internal_rows_to_table(
    std::span<const InternalCutRow> rows,
    std::span<const CutStateInfo> states,
    std::size_t& skipped,
    bool keep_feasibility = false);

// ─── Manifest ─────────────────────────────────────────────────────────────

struct CutPhaseInfo
{
  int uid {};
  double start_hours {};
  double end_hours {};
  int num_stages {};
  /// Present-value factor of the cost after the phase end, as the run
  /// that wrote the cuts applies it: the annual factor at the end times
  /// the stage `discount_factor` override of the first stage after the
  /// phase (of the phase's own last stage at the horizon end).  This is
  /// the factor a hot start compares against a non-last target phase.
  double discount_factor_end {1.0};
  /// Same annual factor times the override of the phase's OWN last stage:
  /// the rule a target applies at its horizon end (boundary future cost,
  /// `SpliceTarget::boundary_discount_override`).  When the target is the
  /// source truncated at a phase boundary, a boundary splice and a hot
  /// start into the target's last phase compare against this one, so
  /// loading the case's own cuts is the identity.  Equal to
  /// `discount_factor_end` for the last phase.
  /// Unset when read from a manifest written before 1.4.0.
  std::optional<double> discount_factor_last {};
};

struct CutSceneInfo
{
  int uid {};
  double probability {1.0};
};

struct CutLineageEntry
{
  std::string role {};  ///< boundary | hot_start | parent | cascade_parent
  std::string manifest_sha256 {};
  std::string path {};
  std::string origin {};
};

struct CutManifest
{
  int format_version {manifest_format_version};
  std::string origin {"gtopt"};  ///< gtopt | plp | transform
  std::string status {"uncertified"};  ///< uncertified | imported | validated

  // payload
  std::string payload_file {};
  std::string payload_sha256 {};
  std::string file_sha256 {};
  std::uint64_t num_cuts {0};

  // producer
  std::string tool {"gtopt"};
  std::string version {};
  std::string git_sha {};
  std::string run_id {};
  std::string created_at {};
  std::string method {};

  // case
  std::string case_name {};
  std::string case_hash {};  ///< model_input_hash of the run (may be empty)
  std::string planning_sha256 {};
  std::string options_sha256 {};

  // simulated horizon of the generating run
  double horizon_hours {0.0};
  int num_stages {0};
  int num_phases {0};
  std::string start_date {};  ///< optional calendar date of t = 0
  std::vector<CutPhaseInfo> phases {};

  // representative point of the cuts
  std::optional<int> representative_phase_uid {};
  double representative_hours {0.0};
  bool cost_to_go_to_source_end {true};

  // discounting
  double annual_discount_rate {0.0};
  std::string discount_convention {"stage_start_annual_compound"};
  std::string pv_reference {"simulation_start"};
  bool stage_discount_overrides {false};
  bool probability_folded {true};

  // units
  std::string currency {"USD"};  ///< catalog symbol of the rhs / alpha unit
  double rhs_scale {1.0};  ///< rhs: physical = stored x scale
  double scale_objective {1.0};
  std::string coefficient_basis {"physical"};
  std::vector<CutStateInfo> states {};

  // scenarios
  std::vector<CutSceneInfo> scenes {};
  std::string cut_sharing {};
  std::string cut_layout {"per_scene"};  ///< per_scene | averaged | shared

  std::vector<CutLineageEntry> lineage {};

  // origin == transform
  std::string parent_manifest_sha256 {};
  std::string operations_json {"[]"};  ///< raw JSON array

  // certification (written by gtopt-cuts certify)
  std::string certification_level {};
  std::string certification_key_id {};
};

/// Serialize (2-space indent, stable member order).
[[nodiscard]] std::string manifest_to_json(const CutManifest& m);

/// Parse a manifest; unknown members are ignored (forward compatible),
/// a wrong `format` / newer `format_version` is an error.
[[nodiscard]] std::expected<CutManifest, std::string> parse_manifest(
    std::string_view json);

[[nodiscard]] std::filesystem::path manifest_path_for(
    const std::filesystem::path& cuts);
[[nodiscard]] std::filesystem::path signature_path_for(
    const std::filesystem::path& cuts);

/// The manifest sidecar a READER uses for @p cuts: `manifest_path_for` when
/// it exists; for a compressed `x.csv.zst` / `x.csv.gz` without its own
/// sidecar, the one written for the uncompressed `x.csv`
/// (`x.csv.manifest.json`) — a cut file compressed after it was written
/// keeps its provenance.  Otherwise `manifest_path_for(cuts)` (the caller
/// finds no file there and reports it missing).
[[nodiscard]] std::filesystem::path find_manifest_path_for(
    const std::filesystem::path& cuts);
/// The signature sidecar matching `find_manifest_path_for(cuts)`.
[[nodiscard]] std::filesystem::path find_signature_path_for(
    const std::filesystem::path& cuts);

// ─── Verification ─────────────────────────────────────────────────────────

enum class CutVerifyMode : std::uint8_t
{
  off,
  warn,
  strict,
};

[[nodiscard]] std::optional<CutVerifyMode> parse_cut_verify_mode(
    std::string_view s);
[[nodiscard]] std::string_view cut_verify_mode_name(CutVerifyMode m);

/// `load_trusted_cut_keys`: trusted_key_file.hpp.

/// Outcome of one verification.
struct CutVerifyReport
{
  std::filesystem::path path {};
  CutFileFormat format {CutFileFormat::text};
  bool has_manifest {false};
  bool payload_ok {false};
  bool has_signature {false};
  bool signature_ok {false};
  std::string key_id {};
  std::string manifest_sha256 {};
  std::string payload_sha256 {};
  std::optional<CutManifest> manifest {};
  std::vector<std::string> problems {};  ///< integrity / trust failures
  std::vector<std::string> notes {};  ///< compatibility (never fatal)

  /// True when strict mode accepts the file.
  [[nodiscard]] bool trusted() const noexcept
  {
    return has_manifest && payload_ok && signature_ok;
  }
  [[nodiscard]] std::string_view signature_state() const;
  [[nodiscard]] std::string to_json() const;
};

/// Verify a cut file: manifest present, canonical payload hash, minisign
/// signature of the manifest against @p trusted.  Cheap (one parse, one
/// hash, one signature).  @p case_hash (may be empty) is compared to the
/// manifest's and a difference is a NOTE: boundary cuts legitimately come
/// from another system.
[[nodiscard]] CutVerifyReport verify_cut_file(
    const std::filesystem::path& path,
    const std::vector<MinisignPublicKey>& trusted,
    std::string_view case_hash = {});

// ─── Splice (source manifest → target run) ────────────────────────────────

/// What the target run looks like at its boundary.
struct SpliceTarget
{
  double horizon_hours {0.0};
  /// The target's phases (uid, start / end hours); used by the hot-start
  /// splice (per-phase present-value shift).  `discount_factor_end` is the
  /// factor the target LP applies to the cost after the phase end: the
  /// annual factor at the end times the stage `discount_factor` override
  /// (`phase_discount_override`), as in the run manifest.
  std::vector<CutPhaseInfo> phases {};
  double annual_discount_rate {0.0};
  /// Stage `discount_factor` override the cost after each phase carries
  /// (phase uid → override of the first stage after the phase, or of the
  /// phase's last stage at the horizon end; 1 = none).
  std::map<int, double> phase_discount_override {};
  /// The override at the horizon end (the last stage's `discount_factor`):
  /// what the boundary future cost carries in the target LP.
  double boundary_discount_override {1.0};
  /// Some target stage sets its own `discount_factor`.
  bool stage_discount_overrides {false};
  std::vector<CutSceneInfo> scenes {};
  /// (class, name, uid) of every state-capable element of the target, in
  /// lookup priority order (VolumeRight, Reservoir, Battery, Junction).
  struct Element
  {
    std::string cls;
    std::string name;
    int uid;
  };
  std::vector<Element> elements {};
};

/// Manual overrides (options / CLI).  Each one replaces the matching part
/// of the automatic plan.
struct SpliceOverrides
{
  std::optional<double> scale {};  ///< replaces the time × probability factor
  std::string phase_map {};  ///< "src:dst,..." (dst ignored for a boundary)
  std::string state_map {};  ///< "old:new,..." (empty new = drop)
  std::optional<double> source_discount_rate {};
  std::optional<double> target_discount_rate {};
  std::optional<double> pv_offset_hours {};  ///< target t=0 at source t=off
  std::string target_currency {};  ///< empty = keep the source currency
  bool fail_on_missing_state {false};
  /// Target present-value factor of the automatic shift: `true` (default,
  /// `cut_target_discount = stage`) = the factor the target LP applies,
  /// i.e. the annual factor times the target's stage `discount_factor`
  /// override at the cut time; `false` (`annual`, the behaviour before
  ///) = the annual factor only, ignoring the overrides.
  bool target_stage_discount {true};
};

/// `cut_target_discount` / `hot_start_cut_target_discount`: `stage`
/// (default) → true, `annual` → false, anything else → nullopt.
[[nodiscard]] std::optional<bool> parse_target_discount_mode(
    std::string_view s);

enum class SpliceMode : std::uint8_t
{
  off,
  automatic,
};

/// What the spliced cuts become in the target run.
enum class SpliceRole : std::uint8_t
{
  boundary,  ///< one source phase → the target's terminal future cost
  hot_start,  ///< every phase → the same / mapped target phase
};

[[nodiscard]] std::optional<SpliceMode> parse_splice_mode(std::string_view s);

struct SplicePlan
{
  SpliceRole role {SpliceRole::boundary};
  std::optional<int> select_phase {};
  double time_factor {1.0};
  /// hot start: source phase → target phase (empty = identity), source
  /// phases whose rows are dropped, per-source-phase PV factor
  std::map<int, int> phase_map {};
  std::set<int> drop_phases {};
  std::map<int, double> phase_time_factor {};
  std::map<int, double> scene_factor {};  ///< scene uid → probability ratio
  std::optional<double> manual_scale {};
  std::vector<std::pair<std::string, std::string>> renames {};  ///< old→new
  std::vector<std::string> drops {};
  std::map<std::string, double> unit_factor {};  ///< header → coef factor
  double rhs_factor {1.0};  ///< rhs scale x currency conversion
  std::vector<std::string> log {};
  std::vector<std::string> warnings {};

  [[nodiscard]] bool identity() const noexcept;
  /// JSON array of the applied operations (manifest / run record).
  [[nodiscard]] std::string operations_json() const;
};

/// Compute the splice of @p table (described by @p manifest, nullptr for a
/// file without manifest) into @p target.  Without a manifest only the
/// manual overrides apply; the error lists what is missing when a step
/// needs metadata that is not there.
[[nodiscard]] std::expected<SplicePlan, std::string> plan_splice(
    const CutTable& table,
    const CutManifest* manifest,
    const SpliceTarget& target,
    const SpliceOverrides& ov,
    SpliceMode mode,
    SpliceRole role = SpliceRole::boundary);

/// Apply @p plan: select the phase (dropping the phase column) or, for a
/// hot start, map / drop phases, rename / drop states, multiply rhs and
/// coefficients (hot start: `time_factor` is the row's phase factor).  Factor
/// order (fixed, so the Python tool reproduces it bit for bit): `v *
/// scene_factor * time_factor` (or `v * manual_scale`), then `rhs * rhs_factor`
/// and `coef * unit_factor`.
[[nodiscard]] std::expected<CutTable, std::string> apply_splice(
    const CutTable& table, const SplicePlan& plan);

/// `exp(-log1p(rate) * hours / 8760)` — gtopt's stage discount factor.
[[nodiscard]] double discount_factor_at(double annual_rate, double hours);

/// Parse "a:b,c:d" (also accepts `=` and `;`); an empty value is allowed.
[[nodiscard]] std::expected<std::vector<std::pair<std::string, std::string>>,
                            std::string>
parse_pair_list(std::string_view text);

// ─── Lineage registry (per process run) ───────────────────────────────────

/// Records the cut manifests a run loaded (boundary / hot start) and the
/// ones it wrote, so every written manifest lists its parents.  Reset at
/// the start of each run with `RunManifest::begin_run`.
class CutLineage
{
public:
  static CutLineage& instance();
  void reset();
  void add_loaded(CutLineageEntry entry);
  void add_written(const std::filesystem::path& path, CutLineageEntry entry);
  /// Loaded entries plus every written one except @p self.
  [[nodiscard]] std::vector<CutLineageEntry> lineage_for(
      const std::filesystem::path& self) const;
  /// JSON array of verification / splice records for the run manifest.
  void add_audit_record(std::string json_object);
  [[nodiscard]] std::string audit_json() const;

private:
  mutable std::mutex m_mutex_;
  std::vector<CutLineageEntry> m_loaded_;
  std::vector<std::pair<std::string, CutLineageEntry>> m_written_;
  std::vector<std::string> m_audit_;
};

}  // namespace gtopt::cuts
