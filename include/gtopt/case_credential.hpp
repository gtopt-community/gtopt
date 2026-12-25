/**
 * @file      case_credential.hpp
 * @brief     Signed input-case credential (`gtopt_case.cred.json`)
 * @date      2026-12-01
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A converted or reviewed case carries a credential next to its planning
 * JSON, the same scheme as the audited cut files:
 *
 *   gtopt_case.cred.json          provenance + SHA-256 of every input file
 *   gtopt_case.cred.json.minisig  minisign (Ed25519) signature of it
 *
 * The signature covers the credential bytes and the credential pins the
 * SHA-256 of every input file, so one signature certifies the case.  The
 * credential can also pin the expected LP fingerprint (fingerprint v2
 * roots per scene / phase) and the cut files the case may load as
 * boundary cuts.  Format, hash definition and the verification tiers:
 * docs/design/certification-spec.md.  The Python twin (writer, certify, verify)
 * is `scripts/gtopt_check_fingerprint/_case.py` (`gtopt-case`).
 *
 * Verification (`integrity_options.input_verify = off | warn | strict`,
 * default warn) runs in three stages:
 *
 *  1. activation (after the options are final, before the LP build):
 *     signature, expiry, the planning JSON / PAMPL hashes (cheap), and
 *     the data-table hashes when the security tier is `full` and the run
 *     manifest is off;
 *  2. pre_solve (after the LP build): the resolved options hash, the data
 *     tables against the hashes the run manifest already took (never a
 *     second hash) and the pinned LP fingerprint roots (fingerprint v2;
 *     a mismatch names the class and the element);
 *  3. cut load: a boundary-cut file must be one the credential allows.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/cut_audit.hpp>
#include <gtopt/minisign.hpp>
#include <gtopt/run_manifest.hpp>

namespace gtopt
{
struct LpFingerprint;
}  // namespace gtopt

namespace gtopt::case_cred
{

inline constexpr std::string_view credential_format = "gtopt-case-credential";
inline constexpr int credential_format_version = 1;
inline constexpr std::string_view credential_file_name = "gtopt_case.cred.json";
inline constexpr std::string_view signature_suffix = ".minisig";
/// Largest case credential read (about 200 bytes per certified file).
inline constexpr std::size_t credential_max_bytes = 64UZ * 1024 * 1024;

/// Trust directory of the case-signing keys (see
/// docs/design/certification-spec.md for why it is separate from the cut keys).
inline constexpr std::string_view trust_dir_env = "GTOPT_CASE_TRUST_DIR";
inline constexpr std::string_view default_trust_dir = "/etc/gtopt/case_keys.d";

using VerifyMode = cuts::CutVerifyMode;

/// How the data tables (roles other than the cheap ones) are checked.
enum class TableCheck : std::uint8_t
{
  skip,  ///< light tier: not hashed, logged
  hash,  ///< full tier without manifest: hashed at activation
  manifest,  ///< compared with the run manifest hashes at pre_solve
};

[[nodiscard]] std::string_view table_check_name(TableCheck t) noexcept;

/// One certified input file (path relative to the credential directory).
struct CredentialFile
{
  std::string role {};
  std::string path {};
  std::uint64_t size {0};
  std::string sha256 {};
};

/// One boundary-cut file the case may load.
struct CredentialCut
{
  std::string cut_manifest_id {};  ///< SHA-256 of the cut manifest bytes
  std::string payload_sha256 {};  ///< canonical payload hash
  std::string path {};  ///< informational
};

/// Expected LP fingerprint of one (scene, phase) cell.
struct CredentialCell
{
  int scene_uid {0};
  int phase_uid {0};
  std::string structural {};
  std::string values_exact {};
  std::string values_rounded {};
  std::string flat {};
  /// Optional per-class nodes (`class -> exact digest`): a mismatch then
  /// names the class.
  std::map<std::string, std::string> classes {};
  /// Optional certified reference fingerprint file (relative to the
  /// credential): a mismatch then names the element (uid).
  std::string reference {};
};

/// One state variable of the case with its physical unit: the
/// units a loaded cut file's states must be in.  Identity as in the cut
/// manifests (`cuts::CutStateInfo`): class, name, attribute.
struct CredentialState
{
  std::string cls {};  ///< element class (`Reservoir`, `Battery`, ...)
  std::string name {};
  int uid {-1};  ///< informational
  std::string attribute {std::string {cuts::default_state_attribute}};
  std::string unit {};  ///< catalog symbol (`hm3`, `MWh`) or `unknown`
};

struct CaseCredential
{
  int format_version {credential_format_version};
  std::string status {"uncertified"};  ///< uncertified | certified

  // certification (set by the signer)
  std::string certification_level {};
  std::string certification_key_id {};

  // producer (cut-manifest names) + owner provenance
  std::string tool {};
  std::string version {};
  std::string git_sha {};
  std::string created_at {};
  std::string author {};

  // source data the case was made from
  std::string source_description {};
  std::string source_hash {};

  // case
  std::string case_name {};
  std::string model_options_sha256 {};  ///< JCS model options; empty = no pin
  std::string expires_at {};  ///< `YYYY-MM-DDTHH:MM:SSZ`; empty = never

  std::vector<CredentialFile> inputs {};
  std::string inputs_digest {};

  int fingerprint_level {0};  ///< 0 = no fingerprint pinned
  std::vector<CredentialCell> cells {};

  std::vector<CredentialCut> cuts {};

  /// `state_variables` (optional): the units of the case's state
  /// variables.  Credentials written before it was introduced have none
  /// (`has_state_variables == false`) and still verify.
  bool has_state_variables {false};
  std::vector<CredentialState> state_variables {};
};

/// Parse a credential; unknown members are ignored (forward compatible),
/// a wrong `format` / newer `format_version` / malformed hash is an error.
[[nodiscard]] std::expected<CaseCredential, std::string> parse_credential(
    std::string_view json);

/// SHA-256 of the `SHA256SUMS` text of @p inputs (`<sha256>  <path>\n`
/// lines sorted by path; attestation::sha256sums_text).
[[nodiscard]] std::string compute_inputs_digest(
    const std::vector<CredentialFile>& inputs);

/// The expected cell of a level >= 2 fingerprint file written by gtopt
/// (`lp_fingerprint_scene_S_phase_P.json`): roots and class nodes;
/// `reference` is left empty for the caller to set.
[[nodiscard]] std::expected<CredentialCell, std::string>
cell_from_fingerprint_file(const std::filesystem::path& path);

/// True for the roles hashed in every tier (small text files).
[[nodiscard]] bool cheap_role(std::string_view role) noexcept;

/// `<dir of planning_json>/gtopt_case.cred.json`.
[[nodiscard]] std::filesystem::path credential_path_for(
    const std::filesystem::path& planning_json);

/// The resolved security tier for the table hashes
/// (`costly_security_checks_enabled()`, security_checks.hpp): true = full.
[[nodiscard]] bool security_checks_full();

/// Outcome of verifying one credential.
struct CaseVerifyReport
{
  std::filesystem::path path {};
  bool has_credential {false};
  bool has_signature {false};
  bool signature_ok {false};
  std::string key_id {};
  /// Base64 key line of the trusted key that verified the signature
  /// (`MinisignPublicKey::base64`); empty unless `signature_ok`.  The run
  /// policy's `case_signing_keys` rule compares it with its pinned keys.
  std::string signer_public_key {};
  std::string credential_id {};  ///< SHA-256 of the credential bytes
  std::optional<CaseCredential> credential {};
  std::size_t files_verified {0};
  std::size_t tables_skipped {0};
  std::size_t tables_deferred {0};
  std::vector<std::string> problems {};  ///< integrity / trust failures
  std::vector<std::string> notes {};  ///< informational, never fatal

  /// True when strict mode accepts the credential.
  [[nodiscard]] bool trusted() const noexcept
  {
    return has_credential && signature_ok && problems.empty();
  }
  [[nodiscard]] std::string_view signature_state() const;
  [[nodiscard]] std::string to_json() const;
};

/// Verify the credential at @p cred_path: signature against @p trusted,
/// expiry against @p now_utc, every planning file of @p planning_files
/// (absolute or relative to the cwd) listed with its hash, the cheap
/// files hashed, the data tables per @p tables.
[[nodiscard]] CaseVerifyReport verify_credential(
    const std::filesystem::path& cred_path,
    const std::vector<std::filesystem::path>& planning_files,
    const std::vector<MinisignPublicKey>& trusted,
    std::string_view now_utc,
    TableCheck tables,
    const std::set<std::string>& revoked = {});

/// Revocation list of a trust directory: the key ids (16 upper-case hex
/// digits, minisign style) listed in `<trust_dir>/revoked.list`, one per
/// line as `KEYID [date] [reason]`, `#` comments.  A signature by a
/// revoked key is rejected whatever its date.
[[nodiscard]] std::set<std::string> load_revoked_key_ids(
    const std::filesystem::path& trust_dir);

/// File name of the revocation list inside a trust directory.
inline constexpr std::string_view revoked_list_name = "revoked.list";

/// Compare the data tables of @p report deferred to the manifest with the
/// manifest @p entries; certified tables that were read must match.
/// Returns the new problems (also appended to the report).
std::vector<std::string> check_against_manifest(
    CaseVerifyReport& report, const std::vector<ManifestEntry>& entries);

/// Process-wide state of the credential checks of the current run.
class CaseCredentialGuard
{
public:
  static CaseCredentialGuard& instance();

  CaseCredentialGuard() = default;
  CaseCredentialGuard(const CaseCredentialGuard&) = delete;
  CaseCredentialGuard& operator=(const CaseCredentialGuard&) = delete;
  CaseCredentialGuard(CaseCredentialGuard&&) = delete;
  CaseCredentialGuard& operator=(CaseCredentialGuard&&) = delete;
  ~CaseCredentialGuard() = default;

  void reset();

  /// What `activate` decided.
  struct Activation
  {
    /// Fingerprint level a credential needs (0 = none pinned; 2 when a
    /// value root is pinned): the run must reach it.
    int required_fingerprint_level {0};
  };

  /// Stage 1.  @p credential_override = `integrity_options.case_credential`
  /// (empty = next to each planning file).  @p manifest_on / @p full give
  /// the table tier.  A strict failure is an error ("Invalid case
  /// credential: ...").
  [[nodiscard]] std::expected<Activation, std::string> activate(
      VerifyMode mode,
      const std::vector<std::string>& planning_files,
      const std::string& credential_override,
      const std::string& trust_dir,
      bool manifest_on,
      bool full);

  /// Stage 2a: SHA-256 of `attestation::jcs_model_options` of the
  /// resolved options (run-environment members left out).
  [[nodiscard]] std::expected<void, std::string> check_options(
      std::string_view model_options_sha256);

  /// Stage 2b: data tables against the hashes the run manifest took.
  [[nodiscard]] std::expected<void, std::string> check_pre_solve(
      const std::vector<ManifestEntry>& entries);

  /// One built LP cell.
  struct BuiltCell
  {
    int scene_uid {0};
    int phase_uid {0};
    const LpFingerprint* fingerprint {nullptr};
  };

  /// Stage 2c (after the LP build, before the solve): the pinned LP
  /// fingerprint roots; a mismatch names the class (class nodes) and the
  /// element (reference file), as `gtopt_check_fingerprint values-diff`.
  [[nodiscard]] std::expected<void, std::string> check_fingerprints(
      const std::vector<BuiltCell>& cells);

  /// True when a credential pins an LP fingerprint.
  [[nodiscard]] bool pins_fingerprint() const;

  /// Stage 3: a boundary-cut file being loaded.  No-op when inactive or
  /// when no credential lists cut files.
  [[nodiscard]] std::expected<void, std::string> check_cut(
      std::string_view path,
      std::string_view manifest_sha256,
      std::string_view payload_sha256);

  /// Stage 3b: the state-variable units of a cut file being loaded
  /// (@p states, its manifest's state table; nullptr = the file has no
  /// manifest) against the units the credential pins
  /// (`state_variables`).  A pinned state in another unit is a problem
  /// (strict: error, warn: warning).  A credential without units (older
  /// format) or a file without a manifest only adds a note.  No-op when
  /// inactive (`input_verify = off`).
  [[nodiscard]] std::expected<void, std::string> check_cut_units(
      std::string_view path, const std::vector<cuts::CutStateInfo>* states);

  [[nodiscard]] bool active() const;
  [[nodiscard]] VerifyMode mode() const;
  /// Copy of the per-credential reports of the run.
  [[nodiscard]] std::vector<CaseVerifyReport> reports() const;
  /// `case_credential_id` of the run: the id of the single credential, or
  /// the ids joined by `,` (empty without a credential).
  [[nodiscard]] std::string credential_id() const;
  /// `"case_credential"` JSON object for the run manifest (empty when
  /// inactive).
  [[nodiscard]] std::string manifest_json() const;

private:
  /// Log or fail per mode; @p stage names the check.
  [[nodiscard]] std::expected<void, std::string> conclude(
      std::string_view stage, const std::vector<std::string>& problems);
  void publish_to_manifest() const;

  mutable std::mutex m_mutex_;
  bool m_active_ {false};
  VerifyMode m_mode_ {VerifyMode::warn};
  TableCheck m_tables_ {TableCheck::skip};
  std::vector<CaseVerifyReport> m_reports_;
  std::vector<std::string> m_stages_;
  std::vector<std::string> m_violations_;
};

/// Resolve the trust directory: @p option, else `$GTOPT_CASE_TRUST_DIR`,
/// else `/etc/gtopt/case_keys.d`.
[[nodiscard]] std::string resolve_trust_dir(const std::string& option);

}  // namespace gtopt::case_cred
