/**
 * @file      confidential_mode.hpp
 * @brief     Confidential market mode: sealed inputs, key handling and the
 *            sinks that must not leak offer data
 * @date      2026-12-02
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Loading the first sealed input (`*.gtseal`, see sealed_file.hpp) puts
 * the process in CONFIDENTIAL MARKET MODE, one process-wide flag that
 * every sink checks:
 *
 *  - core dumps are disabled (`PR_SET_DUMPABLE = 0`, `RLIMIT_CORE = 0`):
 *    an intentional exception to the "core dumps always on" rule;
 *  - debug / trace logging is refused (a startup error);
 *  - model files (`lp_debug`, `--lp-file`, error LPs, `lp_only`), solver
 *    log files, solver console echo, infeasibility diagnostics,
 *    `fcut_log` and value fingerprints are refused or never produced;
 *  - the confidential reserve-market data never reaches the planning
 *    snapshots, the options JSON of the manifest / certificate / policy,
 *    or the public outputs; the per-offer audit is sealed (or omitted);
 *  - with `integrity_options.encrypt_outputs` every output file is sealed
 *    to the operator key.
 *
 * There is deliberately no override from the CLI or JSON.  See
 * docs/security/encrypted-inputs.md for the full sink table.
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/integrity_options.hpp>
#include <gtopt/minisign.hpp>
#include <gtopt/sealed_file.hpp>

namespace arrow::io
{
class OutputStream;
}  // namespace arrow::io

namespace gtopt
{

struct PlanningOptions;
struct Planning;

/// Environment variable naming the decrypt key FILE (never the key).
inline constexpr std::string_view kDecryptKeyFileEnv = "GTOPT_DECRYPT_KEY_FILE";

/// Placeholder printed instead of a confidential value.
inline constexpr std::string_view kRedacted = "<redacted>";

/// One sealed input the run opened.
struct SealedSource
{
  std::string role {};
  std::string path {};
  std::string key_id {};
  std::string signer_key_id {};  ///< minisign key id, empty = unsigned
};

class ConfidentialMode
{
public:
  /// Precedence of the decrypt key file sources (higher wins).
  enum class KeySource : unsigned char
  {
    none = 0,
    option = 1,
    env = 2,
    cli = 3,
  };

  static ConfidentialMode& instance();

  ConfidentialMode() = default;
  ConfidentialMode(const ConfidentialMode&) = delete;
  ConfidentialMode& operator=(const ConfidentialMode&) = delete;
  ConfidentialMode(ConfidentialMode&&) = delete;
  ConfidentialMode& operator=(ConfidentialMode&&) = delete;
  ~ConfidentialMode();

  [[nodiscard]] bool active() const noexcept
  {
    return m_active_.load(std::memory_order_acquire);
  }

  /// Start of a run: leave the mode, drop the key (zeroed) and the
  /// sources, restore the core-dump settings saved on entry.
  void reset();

  /// Offer a decrypt key file; kept when @p source ranks at least as high
  /// as the current one.
  void offer_key_file(std::string path, KeySource source);
  [[nodiscard]] std::optional<std::string> key_file() const;

  /// Offer the signer allow-list directory and the signature policy;
  /// kept when @p source ranks at least as high as the current one.
  void offer_signer_policy(std::optional<std::string> keys_dir,
                           std::optional<bool> require,
                           KeySource source);
  /// Offer every input-side option of @p io (decrypt key file, signer
  /// policy) with precedence `option`.
  void offer_options(const IntegrityOptions& io);

  /// Enter the mode (idempotent): refuses debug / trace logging, disables
  /// core dumps.  Called before the first byte is decrypted.
  [[nodiscard]] std::expected<void, std::string> enter();

  /// Read and decrypt @p sealed_path (role @p role) in memory, enter the
  /// mode, record the CIPHERTEXT in the run manifest (role
  /// @p manifest_role, variant `<variant>+gtseal:<key id>`).
  [[nodiscard]] std::expected<std::shared_ptr<seal::PlainBuffer>, std::string>
  open_sealed(const std::filesystem::path& sealed_path,
              std::string_view role,
              std::string_view manifest_role,
              std::string_view variant,
              std::size_t max_bytes);

  [[nodiscard]] std::vector<SealedSource> sources() const;

  /// Output side, from the resolved options (after every merge): loads
  /// the extra recipients and remembers the output root.
  [[nodiscard]] std::expected<void, std::string> configure_outputs(
      const PlanningOptions& options, std::filesystem::path output_root);

  /// Every output file is sealed (`encrypt_outputs`, confidential mode).
  [[nodiscard]] bool encrypt_outputs() const noexcept
  {
    return active() && m_encrypt_outputs_.load(std::memory_order_acquire);
  }
  /// The confidential audit is written sealed (`confidential_audit`
  /// != `omit`).
  [[nodiscard]] bool audit_sealed() const noexcept
  {
    return m_audit_sealed_.load(std::memory_order_acquire);
  }
  /// How an output file is written (confidential mode).
  enum class OutputPolicy : std::uint8_t
  {
    plain,  ///< plaintext
    sealed,  ///< `<path>.gtseal` to the operator + seal_recipients
    omitted,  ///< not written (`confidential_audit = omit`)
  };
  /// Policy of the output file @p p: plain outside confidential mode;
  /// run metadata (`run_metadata_output`) stays plain; sealed with
  /// `encrypt_outputs`; a price-revealing output
  /// (`price_revealing_output`) is sealed (or omitted) by default.
  [[nodiscard]] OutputPolicy output_policy(
      const std::filesystem::path& p) const;

  /// Operator public key + `seal_recipients`.
  [[nodiscard]] std::vector<seal::PublicKey> recipients() const;
  /// `output:<path relative to the output root>`.
  [[nodiscard]] std::string output_role(const std::filesystem::path& p) const;

  /// Seal @p plain into `<path>.gtseal` (written atomically, 0600).
  [[nodiscard]] std::expected<std::filesystem::path, std::string> write_sealed(
      const std::filesystem::path& path, std::string_view plain) const;

private:
  mutable std::mutex m_mutex_;
  std::atomic<bool> m_active_ {false};
  std::atomic<bool> m_encrypt_outputs_ {false};
  std::atomic<bool> m_audit_sealed_ {true};
  std::atomic<bool> m_publish_requirement_dual_ {false};
  std::string m_key_file_ {};
  KeySource m_key_source_ {KeySource::none};
  std::unique_ptr<seal::SecretKey> m_key_ {};
  std::string m_keys_dir_ {};
  KeySource m_keys_dir_source_ {KeySource::none};
  std::optional<bool> m_require_signature_ {};
  KeySource m_require_source_ {KeySource::none};
  std::optional<std::vector<MinisignPublicKey>> m_signer_keys_ {};

  /// Verify `<sealed_path>.minisig` over @p ciphertext; the signer key id
  /// (empty when unsigned and not required).
  [[nodiscard]] std::expected<std::string, std::string> verify_signer(
      const std::filesystem::path& sealed_path,
      std::span<const unsigned char> ciphertext);
  std::vector<SealedSource> m_sources_ {};
  std::vector<seal::PublicKey> m_extra_recipients_ {};
  std::filesystem::path m_output_root_ {};
#ifndef _WIN32
  // Core-dump settings saved by activation and restored by reset (POSIX).
  bool m_dumps_saved_ {false};
#  ifdef __linux__
  int m_saved_dumpable_ {1};  // prctl(PR_GET_DUMPABLE): Linux only
#  endif
  unsigned long long m_saved_core_cur_ {0};
  unsigned long long m_saved_core_max_ {0};
#endif
};

/// True when the output (`<class>/<field>_<sol|dual|cost>` file) can
/// reveal an offer price directly or by inference, so confidential market
/// mode seals it: every reduced cost (`*_cost`), every dual except the
/// energy LMPs (`Bus`) and the line duals (differences of LMPs), and the
/// ReserveMarket clearing price / payments.  @p publish_requirement_dual
/// (`reserve_market_options.publish_requirement_dual`) keeps the
/// ReserveZone requirement duals and the clearing price public.  The
/// full table is docs/security/encrypted-inputs.md, "Output audit".
[[nodiscard]] bool price_revealing_output(
    std::string_view class_name,
    std::string_view field_stem,
    bool publish_requirement_dual) noexcept;

/// `(class, field stem)` of an output path relative to the output root:
/// `<Class>/<stem>.parquet/scene=…/…` or `<Class>/<stem>_s<N>_p<M>.csv…`;
/// nullopt for a path outside a class directory.
[[nodiscard]] std::optional<std::pair<std::string, std::string>>
output_class_field(const std::filesystem::path& rel);

/// Shorthand for `ConfidentialMode::instance().active()`.
[[nodiscard]] bool confidential_mode_active() noexcept;

/// True for the run-metadata files that stay plaintext even under
/// `encrypt_outputs` and are written through the output policy
/// (@p rel relative to the output directory): `solution.csv` (status and
/// effort per cell, `obj_value` left empty in confidential mode) and
/// `pricing.csv`, the MIP pricing provenance per cell (ids, modes, counts,
/// status and a reason cut to its fixed category,
/// docs/security/encrypted-inputs.md).  `solver_status.json`, the
/// manifest, the certificate, README.md and the logs are written outside
/// it.
[[nodiscard]] bool run_metadata_output(const std::filesystem::path& rel);

/// @p value formatted, or `<redacted>` in confidential mode (for messages
/// that would otherwise print an offer price, a capacity or δ).
[[nodiscard]] std::string confidential_value(double value);
/// As above, formatted `{:.<significant>g}` outside confidential mode (an
/// objective in a log line: it holds the offer-cost term).
[[nodiscard]] std::string confidential_value(double value, int significant);

/// Refuse, with one error naming every offender, the features that would
/// leak offer data: `lp_debug`, `lp_error`, `lp_only`, `--lp-file`,
/// `lp_scales`, `fingerprint_level >= 2` / `deterministic`, `fcut_log`,
/// solver log files / a solver log level, `--trace-log`, debug / trace
/// logging.  No-op outside confidential mode.
[[nodiscard]] std::expected<void, std::string> check_confidential_options(
    const PlanningOptions& options, bool lp_file_requested, bool trace_log);

/// Copy of @p planning without the confidential reserve-market data (every
/// ReserveMarket element and `reserve_market_options.delta_array` /
/// `delta_table`), and the removed part as a planning of its own.
struct ConfidentialSplit
{
  bool any {false};
  std::string confidential_json {};  ///< removed part, planning JSON
};
[[nodiscard]] ConfidentialSplit split_confidential(Planning& planning);

/// Strip the δ rows of @p options (confidential mode only).
void redact_confidential_options(PlanningOptions& options);

/// Open `<path>` for output: plain, or `<path>.gtseal` behind a sealing
/// stream when every output is encrypted.  @p path is updated to the file
/// actually written.  The returned stream hashes the CIPHERTEXT for the
/// output certificate.
///
/// @p confidential: a confidential market output (audit, rejects) —
/// sealed or omitted in confidential mode whatever its name.
[[nodiscard]] std::expected<std::shared_ptr<arrow::io::OutputStream>,
                            std::string>
open_output_stream(std::string& path, bool confidential = false);

/// Write a text output: plain, or sealed when every output is encrypted.
/// Returns the file written.
[[nodiscard]] std::expected<std::filesystem::path, std::string>
write_output_text(const std::filesystem::path& path, std::string_view text);

}  // namespace gtopt
