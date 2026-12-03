/**
 * @file      run_policy.hpp
 * @brief     Signed run policy: trusted keys, policy format, enforcement
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * An approver writes a JSON policy that states what an official run must
 * satisfy (allowed solvers, plugin / binary / input hashes, pinned options,
 * integrity level, limits) and signs it with the stock `minisign` tool.
 * `gtopt --policy FILE` (or `integrity_options.policy_file`) verifies the
 * signature against a trusted public key before anything is solved and
 * enforces the rules; every failure is fatal.  Off by default.
 *
 * Trusted key (never from the case directory, `.gtopt.conf` or the
 * environment):
 *  1. `GTOPT_TEST_POLICY_PUBKEY_FILE` — only in builds with the
 *     `GTOPT_TEST_*` hooks compiled in (not Release); recorded as
 *     `key_source: "test-hook:<path>"`;
 *  2. `/etc/gtopt/policy.pub` when it exists — must be a regular file (no
 *     symlink), and it and its directory owned by root and not group /
 *     world writable; an insecure file is an error, never skipped;
 *  3. the key(s) compiled in with `-DGTOPT_POLICY_PUBKEY_FILE=...`.
 *
 * The enforcement is a check against data the run manifest already
 * collects (`RunManifest`): the manifest is always on with a policy, and
 * its `policy` member records the policy hash, the signer key id, the
 * verification result and every violation.  See docs/design/integrity.md,
 * section 6, and docs/security.md.
 */

#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/minisign.hpp>
#include <gtopt/run_manifest.hpp>

namespace gtopt
{

/// Root-owned system key file that replaces the compiled-in key.
inline constexpr std::string_view system_policy_key_path =
    "/etc/gtopt/policy.pub";

/// Test-only key override (honoured only with `GTOPT_TEST_HOOKS`).
inline constexpr std::string_view test_policy_key_env =
    "GTOPT_TEST_POLICY_PUBKEY_FILE";

/// The trusted public keys and where they came from.
struct TrustedPolicyKeys
{
  std::vector<MinisignPublicKey> keys {};
  /// "compiled-in", "/etc/gtopt/policy.pub" or "test-hook:<path>".
  std::string source {};
};

/// Read a protected key file.  The file must be a regular file (lstat: a
/// symlink is refused), it and its directory owned by @p owner_uid (root =
/// 0 in production) and neither group- nor world-writable; it is opened
/// with O_NOFOLLOW and fstat must match the lstat (same inode).
/// @return nullopt when the file or its directory does not exist, the
///         content otherwise; an error when it exists but is not safe.
[[nodiscard]] std::expected<std::optional<std::string>, std::string>
read_protected_key_file(const std::filesystem::path& path, unsigned owner_uid);

/// Resolve the trusted keys from explicit sources (unit-testable):
/// @p test_override (a path, or nullptr) > @p system_path (checked with
/// @p system_owner_uid) > @p builtin (space-separated key lines).
[[nodiscard]] std::expected<TrustedPolicyKeys, std::string>
load_trusted_policy_keys(std::string_view builtin,
                         const std::filesystem::path& system_path,
                         unsigned system_owner_uid,
                         const char* test_override);

/// The production resolution: `$GTOPT_TEST_POLICY_PUBKEY_FILE` (test hooks
/// only), `/etc/gtopt/policy.pub` (root), the compiled-in keys.
[[nodiscard]] std::expected<TrustedPolicyKeys, std::string>
load_trusted_policy_keys();

/// A pinned option value (scalars only).
using PolicyScalar = std::variant<bool, double, std::string>;

/// A parsed policy (format `gtopt-policy`, version 1).
struct RunPolicy
{
  std::string policy_id {};
  std::string description {};
  /// `YYYY-MM-DDTHH:MM:SSZ`; the policy is void after it.
  std::optional<std::string> expires_at {};
  std::optional<int> min_fingerprint_level {};
  bool require_deterministic {false};
  std::vector<std::string> solvers {};
  std::vector<std::string> plugin_sha256 {};
  std::vector<std::string> binary_sha256 {};
  std::vector<std::string> input_sha256 {};
  std::vector<std::string> model_input_hash {};
  /// Dotted option key (`model_options.demand_fail_cost`) -> value.
  std::vector<std::pair<std::string, PolicyScalar>> options {};
  std::optional<std::uint64_t> max_input_files {};
  std::optional<double> max_input_bytes {};
  bool allow_test_hooks {false};
  /// `integrity.min_input_verify`: the weakest accepted
  /// `integrity_options.input_verify` (`off` < `warn` < `strict`); unset =
  /// no rule.  `"strict"` makes every run verify its case credential.
  std::optional<std::string> min_input_verify {};
  /// `case_signing_keys`: allow-list of the case-signing public keys
  /// (minisign key lines, the format of the case trust directory).  When
  /// set, every case credential of the run must be signed by one of them:
  /// a credential signed by any other key is refused even when that key
  /// is trusted by `case_trust_dir`, and so is an unsigned case or a run
  /// with `input_verify = off`.  Empty = no rule.
  std::vector<MinisignPublicKey> case_signing_keys {};

  static constexpr std::string_view format_name = "gtopt-policy";
  static constexpr int format_version = 1;
};

/// Parse a policy document.  Strict: unknown or duplicate members, wrong
/// types and malformed hashes are errors (a typo must not weaken a rule).
[[nodiscard]] std::expected<RunPolicy, std::string> parse_run_policy(
    std::string_view json);

/// One case credential of the run as the policy sees it.
struct PolicyCaseCredential
{
  std::string path {};  ///< credential path
  /// `verified` | `unsigned` | `invalid` | `no-credential`
  /// (`CaseVerifyReport::signature_state`).
  std::string signature {};
  std::string key_id {};  ///< key id of the signature ("" when unsigned)
  /// Base64 key line of the trusted key that verified the signature
  /// (`MinisignPublicKey::base64`); empty unless `signature == verified`.
  std::string signer_public_key {};
};

/// Rank of an `input_verify` mode (`off` 0, `warn` 1, `strict` 2); -1 for
/// anything else.
[[nodiscard]] constexpr int input_verify_rank(std::string_view mode) noexcept
{
  if (mode == "off") {
    return 0;
  }
  if (mode == "warn") {
    return 1;
  }
  if (mode == "strict") {
    return 2;
  }
  return -1;
}

/// The facts of a run a policy is checked against.  Unset facts are not
/// known yet at that stage, and the rules that need them are skipped.
struct PolicyRunState
{
  std::string now_utc {};  ///< `YYYY-MM-DDTHH:MM:SSZ`
  std::optional<std::string> options_json {};
  std::optional<int> fingerprint_level {};
  std::optional<bool> deterministic {};
  std::optional<std::string> solver {};
  std::optional<std::string> binary_sha256 {};
  std::optional<std::string> model_input_hash {};
  std::vector<ManifestEntry> entries {};
  std::vector<std::string> test_hook_vars {};
  /// Resolved `integrity_options.input_verify` (`off`, `warn`, `strict`).
  std::optional<std::string> input_verify {};
  /// The case credentials the run verified (unset when the credential
  /// guard did not run).
  std::optional<std::vector<PolicyCaseCredential>> case_credentials {};
};

/// Every rule of @p policy that @p state breaks, one message each
/// (`<rule>: <detail>`); empty = compliant.
[[nodiscard]] std::vector<std::string> evaluate_run_policy(
    const RunPolicy& policy, const PolicyRunState& state);

/// Names of the `GTOPT_TEST_*` variables set in the environment that are
/// live hooks (empty when the hooks are compiled out); the test key
/// override itself is not counted (it is recorded as the key source).
[[nodiscard]] std::vector<std::string> active_test_hook_vars();

/// Current UTC time as `YYYY-MM-DDTHH:MM:SSZ`.
[[nodiscard]] std::string policy_utc_now();

/// Process-wide state of the active policy of the current run.
class PolicyGuard
{
public:
  static PolicyGuard& instance();

  /// Drop the policy (start of a run).
  void reset();

  /// Read @p policy_file and its signature @p signature_file (empty =
  /// `<policy_file>.minisig`), verify against @p keys, parse.  On success
  /// the policy is active.
  [[nodiscard]] std::expected<void, std::string> activate(
      const std::filesystem::path& policy_file,
      const std::filesystem::path& signature_file,
      const TrustedPolicyKeys& keys);

  [[nodiscard]] bool active() const;
  [[nodiscard]] bool violated() const;
  [[nodiscard]] std::optional<RunPolicy> policy() const;

  /// Evaluate the policy at @p stage ("activation", "pre_solve",
  /// "final"); new violations are recorded (and published to the
  /// manifest).  Error = at least one violation so far.  No-op when no
  /// policy is active.
  [[nodiscard]] std::expected<void, std::string> check(
      std::string_view stage, const PolicyRunState& state);

  /// Called before a solver plugin is dlopen'ed: an error refuses it when
  /// the policy pins plugin hashes and the file's hash is not allowed.
  [[nodiscard]] std::expected<void, std::string> check_plugin(
      const std::filesystem::path& path);

  /// The `"policy"` object of the run manifest (empty when inactive).
  [[nodiscard]] std::string manifest_json() const;

private:
  void publish_unlocked() const;
  [[nodiscard]] std::string manifest_json_unlocked() const;

  mutable std::mutex m_mutex_;
  std::optional<RunPolicy> m_policy_;
  std::string m_policy_path_;
  std::string m_policy_sha256_;
  std::string m_signature_path_;
  std::string m_signature_sha256_;
  MinisignVerified m_verified_;
  std::string m_key_source_;
  std::vector<std::string> m_stages_;
  std::vector<std::string> m_violations_;
};

/// Manifest-facing facts every stage shares: entries (hashed), the binary
/// hash (`/proc/self/exe`), the test-hook variables and the time.
///
/// The binary hash is only read by the `binary_sha256` rule, so it is
/// computed only when the active policy has that rule (in every
/// security-check mode: a signed rule is an explicit request and a build-id
/// cannot satisfy a SHA-256 list), and once per process (self_exe_sha256()).
[[nodiscard]] PolicyRunState policy_state_from_manifest();

/// The case credentials of the current run as policy facts, from
/// `case_cred::CaseCredentialGuard` (nullopt when the guard is inactive:
/// `input_verify = off` or no planning file).
[[nodiscard]] std::optional<std::vector<PolicyCaseCredential>>
policy_case_credentials();

/// SHA-256 of the running executable (`/proc/self/exe`), computed on first
/// use and cached for the process; "" when it cannot be read.  Returned
/// by value: the test seam below may replace the digest at any time, so
/// a reference into the cache could dangle.
[[nodiscard]] std::string self_exe_sha256();

/// Number of times self_exe_sha256() actually hashed the executable (tests).
[[nodiscard]] int self_exe_sha256_computations() noexcept;

/// Test seam: make self_exe_sha256() return @p digest without hashing the
/// executable (nullopt restores the real, cached digest).  Not reachable
/// from any input; used so the e2e tests never hash a multi-GB
/// instrumented test binary.
void set_self_exe_sha256_for_testing(std::optional<std::string> digest);

}  // namespace gtopt
