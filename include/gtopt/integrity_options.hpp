/**
 * @file      integrity_options.hpp
 * @brief     Run-integrity options: input manifest, fingerprint level,
 *            deterministic mode, signed run policy
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * JSON key: `options.integrity_options`.  Every member is opt-in and
 * unset by default, so a run that does not ask for integrity records
 * behaves (and costs) exactly as before.  See docs/design/integrity.md.
 */

#pragma once

#include <algorithm>
#include <cstddef>

#include <gtopt/basic_types.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

struct IntegrityOptions
{
  /// Write `gtopt_manifest.json` (SHA-256 of every file the run read, the
  /// binary, the solver plugins, the resolved options, argv and `GTOPT_*`
  /// environment), add an `audit` block to `solver_status.json` and tag
  /// Parquet outputs / cut files with `gtopt.manifest_id`.  Default off.
  OptBool manifest {};

  /// LP fingerprint depth (implies `options.lp_fingerprint` when >= 1):
  ///  - 1: structural template (class, variable, context) — the v1 file;
  ///  - 2: + per-(class, variable) Merkle digests over the values
  ///       (bounds, costs, coefficients, RHS) keyed by element uid, exact
  ///       and at 12 significant digits, so a diff names the element;
  ///  - 3: + exact SHA-256 of the flat LP (column-major matrix, bounds,
  ///       objective, integrality) at flatten time.
  /// Unset = 1 when `lp_fingerprint` is on, 0 otherwise.  (The SHA-256
  /// hash chain of the SDDP cuts comes with `manifest`: every cut file
  /// carries `gtopt.cut_chain`.)
  OptInt fingerprint_level {};

  /// Deterministic mode for `gtopt_check_fingerprint reproduce`: one
  /// solver thread per LP, serial SDDP scene / aperture dispatch, and the
  /// manifest switched on.  Slower; meant for audit re-runs, not
  /// production.  Default off.
  OptBool deterministic {};

  /// Signed run policy (JSON, format `gtopt-policy`) the run must satisfy.
  /// Its minisign signature (`policy_signature`, default
  /// `<policy_file>.minisig`) is verified against the trusted key before
  /// anything is solved; a bad signature or a broken rule is fatal.  Turns
  /// the manifest on.  CLI: `--policy`.  Default unset (no policy).  See
  /// docs/design/integrity.md, section 6.
  OptName policy_file {};

  /// Detached minisign signature of `policy_file`; unset =
  /// `<policy_file>.minisig`.
  OptName policy_signature {};

  /// Verification of loaded cut files: `off`, `warn` (default:
  /// log unsigned / tampered / untrusted files and continue) or `strict`
  /// (refuse them).  Cheap: one hash + one signature per file.
  OptName cut_verify {};

  /// Directory of trusted minisign public keys (`*.pub`) for cut
  /// signatures.  Default `$GTOPT_CUT_TRUST_DIR`, else
  /// `/etc/gtopt/cut_keys.d`.  Operator only (`--set`): gtopt ignores the
  /// value of a planning JSON.
  OptName cut_trust_dir {};

  /// Also write the SDDP cuts as an auditable TEXT file
  /// (`<cuts_output stem>.csv` + `.manifest.json`) next to
  /// `cuts_output_file`.  Default off.
  OptBool cut_text_output {};

  /// Embed the cut provenance manifest (`gtopt.cut_manifest`, the same
  /// format-independent payload hash as the text twin) in the internal
  /// SDDP Parquet cut file.  Unset = follows `cut_text_output`.
  OptBool cut_parquet_manifest {};

  /// Seal the cascade level-to-level cut files: per-run
  /// ephemeral key, run-id guard, digest, atomic 0600 writes.  Default
  /// on; `false` restores the unsealed hand-off.
  OptBool cascade_cut_seal {};

  /// Digest kind of the cascade cut seal (`CutSealDigest`, cut_seal.hpp):
  ///  - `file` (default): keyed BLAKE2b over the exact file bytes, in a
  ///    0600 `<file>.seal` sidecar, checked before the file is parsed
  ///    (one streamed hash pass: milliseconds);
  ///  - `rows`: SHA-256 over one canonical text line per cut + HMAC, in
  ///    the Parquet metadata (the pre-2026-12 seal; survives a
  ///    re-encoding of the file, seconds on a large cut set).
  OptName cascade_cut_seal_digest {};

  /// Parquet page CRC32 on the SDDP / cascade cut files: written with
  /// `enable_page_checksum()` and verified on load
  /// (`set_page_checksum_verification`), so a corrupted data page is
  /// reported as a CRC mismatch.  Cheap.  Default on.
  OptBool cut_page_checksum {};

  /// Verification of a hot-start cut file (`sddp_options.cuts_input_file`)
  /// that carries a manifest or is a certified text / Parquet file:
  /// `off`, `warn` (default) or `strict`.
  OptName hot_start_cut_verify {};

  /// Splice of hot-start cuts: `auto` (default: adapt a certified file
  /// from its manifest, per phase) or `off` (load as written).
  OptName hot_start_cut_splice {};
  /// Hot-start phase map `src:dst,...` (phases not listed are dropped).
  OptName hot_start_cut_phase_map {};
  /// Hot-start state renames `old:new,...` (empty new = drop).
  OptName hot_start_cut_state_map {};
  /// Source annual discount rate of the hot-start cuts (default: manifest).
  OptReal hot_start_cut_source_discount_rate {};
  /// Hours from the source start to this case's start (default 0).
  OptReal hot_start_cut_pv_offset_hours {};
  /// Target present-value factor of the hot-start splice: `stage`
  /// (default: the annual factor times the target's stage
  /// `discount_factor` override at each phase end) or `annual` (annual
  /// factor only, the behaviour before).
  OptName hot_start_cut_target_discount {};
  /// Security-check profile (`auto`, `full`, `light`;
  /// security_checks.hpp): `full` runs every integrity check including the
  /// costly full-file SHA-256 of the solver plugins and libraries, `light`
  /// only the cheap ones, `auto` (default) is `full` for an installed gtopt
  /// and `light` in a build tree.  `--security-checks` and
  /// `$GTOPT_SECURITY_CHECKS` take precedence.
  OptName security_checks {};

  /// Verification of the input-case credential `gtopt_case.cred.json`:
  /// `off`, `warn` (default: log an unsigned / tampered / expired
  /// credential and continue; a case without one is logged at info) or
  /// `strict` (refuse it, and refuse a case without a credential).  The
  /// signature and the planning JSON / PAMPL hashes are cheap and always
  /// checked; the data tables are compared with the run-manifest hashes
  /// when the manifest is on, hashed when the security tier is `full`,
  /// else skipped (logged).  CLI: `--input-verify`.  See
  /// docs/design/certification-spec.md.
  OptName input_verify {};

  /// Directory of trusted minisign public keys (`*.pub`) for case
  /// credentials.  Default `$GTOPT_CASE_TRUST_DIR`, else
  /// `/etc/gtopt/case_keys.d`.  Separate from `cut_trust_dir`: the key
  /// that may vouch for a case is not automatically one that may vouch for
  /// cut files.  Operator only (`--set`), like `cut_trust_dir`.
  OptName case_trust_dir {};

  /// Explicit credential file for every planning file; unset = the
  /// `gtopt_case.cred.json` next to each planning file.
  OptName case_credential {};

  /// Output certificate `gtopt_output.cert.json` (+ `.minisig`): `on` /
  /// `off`.  Unset = off, except that `manifest = true` (or anything that
  /// turns the manifest on) and `input_verify = strict` imply it; an
  /// explicit `off` always wins.  CLI: `--output-cert`.  See
  /// docs/design/integrity.md, section 7.
  OptName output_cert {};

  /// Unencrypted minisign secret key that signs the output certificate;
  /// `fd:N` reads it from the inherited descriptor N (run_gtopt's
  /// ephemeral run key).  Unset = `$GTOPT_OUTPUT_SIGN_KEY`, else the
  /// certificate is unsigned.
  OptName output_sign_key {};

  /// Operator X25519 secret key file (`gtopt-seal keygen`) that opens
  /// sealed inputs (`*.gtseal`) in memory.  Must be a regular file owned
  /// by the running user with no group / world permission (0600), never a
  /// symlink.  Precedence: `--decrypt-key-file`, then
  /// `$GTOPT_DECRYPT_KEY_FILE`, then this option (which only reaches
  /// sealed planning files listed after the plaintext file that sets
  /// it).  The key itself never goes on the command line.  Loading a
  /// sealed input enters confidential market mode
  /// (docs/security/encrypted-inputs.md).  Default unset.
  OptName decrypt_key_file {};

  /// Confidential mode only: seal EVERY output file (solution tables,
  /// the reserve-market files, the planning snapshots) to the operator
  /// public key paired with `decrypt_key_file` plus `seal_recipients`.
  /// Outputs are written as `<file>.gtseal` straight through the stream
  /// cipher; no plaintext output is written.  Default off.
  OptBool encrypt_outputs {};

  /// Extra recipients (public key files, `gtopt-seal keygen`) of the
  /// sealed outputs and of the confidential audit, e.g. a regulator or
  /// market monitor.  The operator key paired with `decrypt_key_file` is
  /// always a recipient.  Default none.
  Array<Name> seal_recipients {};

  /// Confidential mode: the per-offer audit (bid prices, δ, non-awarded
  /// offers, offer reduced costs, the priority duals) is `sealed`
  /// (default: written as `*.gtseal` to the operator + `seal_recipients`)
  /// or `omit` (not written at all).
  OptName confidential_audit {};
  /// Allow-list of signer public keys (minisign `*.pub`, one per bidder
  /// and one for the operator) that sealed inputs must be signed with
  /// (`<file>.gtseal.minisig`, over the ciphertext).
  OptName bidder_keys_dir {};
  /// Sealed inputs must carry a valid signature from a key of
  /// `bidder_keys_dir` (default true).  A signature that is present is
  /// always verified.
  OptBool require_bidder_signature {};

  constexpr void merge(const IntegrityOptions& other)
  {
    merge_opt(manifest, other.manifest);
    merge_opt(fingerprint_level, other.fingerprint_level);
    merge_opt(deterministic, other.deterministic);
    merge_opt(policy_file, other.policy_file);
    merge_opt(policy_signature, other.policy_signature);
    merge_opt(cut_verify, other.cut_verify);
    merge_opt(cut_trust_dir, other.cut_trust_dir);
    merge_opt(cut_text_output, other.cut_text_output);
    merge_opt(cut_parquet_manifest, other.cut_parquet_manifest);
    merge_opt(cascade_cut_seal, other.cascade_cut_seal);
    merge_opt(cascade_cut_seal_digest, other.cascade_cut_seal_digest);
    merge_opt(cut_page_checksum, other.cut_page_checksum);
    merge_opt(hot_start_cut_verify, other.hot_start_cut_verify);
    merge_opt(hot_start_cut_splice, other.hot_start_cut_splice);
    merge_opt(hot_start_cut_phase_map, other.hot_start_cut_phase_map);
    merge_opt(hot_start_cut_state_map, other.hot_start_cut_state_map);
    merge_opt(hot_start_cut_source_discount_rate,
              other.hot_start_cut_source_discount_rate);
    merge_opt(hot_start_cut_pv_offset_hours,
              other.hot_start_cut_pv_offset_hours);
    merge_opt(hot_start_cut_target_discount,
              other.hot_start_cut_target_discount);
    merge_opt(security_checks, other.security_checks);
    merge_opt(input_verify, other.input_verify);
    merge_opt(case_trust_dir, other.case_trust_dir);
    merge_opt(case_credential, other.case_credential);
    merge_opt(output_cert, other.output_cert);
    merge_opt(output_sign_key, other.output_sign_key);
    merge_opt(decrypt_key_file, other.decrypt_key_file);
    merge_opt(encrypt_outputs, other.encrypt_outputs);
    if (!other.seal_recipients.empty()) {
      seal_recipients = other.seal_recipients;
    }
    merge_opt(confidential_audit, other.confidential_audit);
    merge_opt(bidder_keys_dir, other.bidder_keys_dir);
    merge_opt(require_bidder_signature, other.require_bidder_signature);
  }

  static constexpr Int max_fingerprint_level = 3;

  /// Members serialised by `json_data_contract<IntegrityOptions>`
  /// (static_assert in json_integrity_options.hpp).
  static constexpr std::size_t json_field_count = 31;

  /// `cut_page_checksum`, default on.
  [[nodiscard]] constexpr bool effective_cut_page_checksum() const noexcept
  {
    return cut_page_checksum.value_or(
        DefaultRef<bool> {"integrity", "cut-page-checksum"});
  }

  [[nodiscard]] constexpr bool effective_deterministic() const noexcept
  {
    return deterministic.value_or(
        DefaultRef<bool> {"integrity", "deterministic"});
  }
  /// A signed run policy is requested (`policy_file` set, non-empty).
  [[nodiscard]] constexpr bool has_policy() const noexcept
  {
    return policy_file.has_value() && !policy_file->empty();
  }
  /// The manifest is on when asked for, and always in deterministic mode
  /// and with a policy (the policy result is recorded in it).
  [[nodiscard]] constexpr bool effective_manifest() const noexcept
  {
    return manifest.value_or(DefaultRef<bool> {"integrity", "manifest"})
        || effective_deterministic() || has_policy();
  }
  /// Fingerprint level, clamped to [0, max_fingerprint_level];
  /// @p lp_fingerprint is `options.lp_fingerprint`.
  [[nodiscard]] constexpr Int effective_fingerprint_level(
      bool lp_fingerprint) const noexcept
  {
    const Int level = fingerprint_level.value_or(
        lp_fingerprint
            ? 1
            : DefaultRef<Int> {"integrity", "fingerprint-level"}.value());
    return std::clamp<Int>(level, 0, max_fingerprint_level);
  }
};

}  // namespace gtopt
