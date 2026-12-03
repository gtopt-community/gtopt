/**
 * @file      cut_audit_lp.hpp
 * @brief     LP-side hooks of the auditable cut files
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Writer: SDDP cuts → text CSV + provenance manifest.  Loader: verify a
 * boundary-cut file (`integrity_options.cut_verify`) and splice it onto the
 * current run (`FutureCost.cut_splice` + overrides), returning the path the
 * boundary loader must read.  See docs/cut-auditing.md.
 */

#pragma once

#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/cut_audit.hpp>
#include <gtopt/error.hpp>

namespace gtopt
{

class PlanningLP;
struct StoredCut;

namespace cuts
{

/// Environment variable naming the default trusted cut-key directory.
inline constexpr std::string_view trust_dir_env = "GTOPT_CUT_TRUST_DIR";
inline constexpr std::string_view default_trust_dir = "/etc/gtopt/cut_keys.d";

/// The run's boundary as a splice target (horizon, discount, scenes, the
/// state-capable elements).
[[nodiscard]] SpliceTarget splice_target_of(const PlanningLP& planning_lp);

/// Fill the run-context fields of @p m (producer, case, horizon, phases,
/// discount, units, scenes) from @p planning_lp.
void fill_run_context(const PlanningLP& planning_lp,
                      CutManifest& m,
                      std::string_view method);

/// Convert SDDP optimality cuts to the text model (`α ≥ rhs + Σ coef·x`,
/// physical units) with the manifest state table.  Cuts without exactly
/// one α column are skipped (counted in @p skipped).
[[nodiscard]] CutTable stored_cuts_to_table(std::span<const StoredCut> cuts,
                                            const PlanningLP& planning_lp,
                                            std::vector<CutStateInfo>& states,
                                            std::size_t& skipped);

/// Build the manifest (origin gtopt, uncertified, lineage) and the logical
/// table of @p cuts, as written next to @p payload_path.
[[nodiscard]] CutManifest build_cut_manifest(
    std::span<const StoredCut> cuts,
    const PlanningLP& planning_lp,
    const std::filesystem::path& payload_path,
    std::string_view method,
    CutTable& table,
    std::size_t& skipped);

/// The manifest JSON embedded as `gtopt.cut_manifest` in the internal
/// SDDP Parquet cut file (`integrity_options.cut_parquet_manifest`).
[[nodiscard]] std::string parquet_cut_manifest_json(
    std::span<const StoredCut> cuts,
    const PlanningLP& planning_lp,
    const std::filesystem::path& parquet_path,
    std::string_view method);

/// Write `<csv_path>` + `<csv_path>.manifest.json` (origin gtopt, status
/// uncertified, lineage from `CutLineage`).  Returns the manifest SHA-256.
[[nodiscard]] std::expected<std::string, Error> export_text_cuts(
    std::span<const StoredCut> cuts,
    const PlanningLP& planning_lp,
    const std::filesystem::path& csv_path,
    std::string_view method);

/// Verify and splice the boundary-cut file @p resolved_path (already
/// resolved against input_directory).  Returns the path to load: the
/// original when the splice is the identity, else a spliced copy under
/// `<output_directory>/cuts_audit/`.  An error only under
/// `cut_verify = strict` (untrusted file) or for an impossible splice.
[[nodiscard]] std::expected<std::string, Error> prepare_boundary_cuts_file(
    const PlanningLP& planning_lp, const std::string& resolved_path);

/// Convert a logical cut table (target names, physical units, a phase
/// column) into internal SDDP cuts of this run: each row is installed on
/// its phase's alpha column (multicut: the scene's) as `alpha - coef . x
/// >= rhs`.  Rows of a phase without alpha (the last), or of a phase or a
/// scene unknown to this case, are skipped, unmatched states dropped
/// (reported in @p warnings); a row without a scene applies to every
/// scene.  An iteration < 1 reads as 1 (reported).  `markov` cut sharing
/// is refused.
[[nodiscard]] std::expected<std::vector<StoredCut>, std::string>
table_to_stored_cuts(const CutTable& t,
                     const PlanningLP& planning_lp,
                     std::vector<std::string>& warnings);

/// Verify and splice the hot-start cut file @p resolved_path
/// (`sddp_options.cuts_input_file`).  An internal SDDP file without a
/// manifest is returned unchanged (the historical path).  A certified
/// text / Parquet file, or an internal file whose splice is not the
/// identity, is verified (`integrity_options.hot_start_cut_verify`),
/// spliced per phase (`hot_start_cut_*`) and converted into
/// `<output>/cuts_audit/<stem>.hotstart.parquet`, whose path is returned.
[[nodiscard]] std::expected<std::string, Error> prepare_hot_start_cuts_file(
    const PlanningLP& planning_lp, const std::string& resolved_path);

}  // namespace cuts
}  // namespace gtopt
