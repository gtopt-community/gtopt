/**
 * @file      run_manifest.hpp
 * @brief     Per-run input manifest (`gtopt_manifest.json`) and audit block
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The manifest answers "exactly what did this run read and with which
 * program?": the SHA-256 of every file the run opened (planning JSON,
 * PAMPL, input tables incl. the format variant actually opened,
 * apertures, MIP start, cut / state files, `.gtopt.conf`, solver `.prm`
 * files), of the gtopt binary and of the solver plugins, plus the
 * resolved options, argv, the `GTOPT_*` environment, the gtopt version
 * and the solver backend.  `gtopt_check_fingerprint manifest verify`
 * re-hashes the inputs independently (Python `hashlib`).
 *
 * Cost model.  Readers call `record_input()` on every successful open;
 * that is a mutex-guarded set insert of the path, nothing else, so a run
 * without `integrity_options.manifest` pays essentially nothing.  When the
 * manifest is enabled, files are hashed (streaming, 1 MiB chunks) on the
 * reading thread as soon as they are recorded, and the entries recorded
 * before the option was known (planning JSON, config file, plugins) are
 * hashed at `enable()`.
 *
 * Scope.  One process-wide instance (`RunManifest::instance()`).
 * `begin_run()` (called by gtopt_main) starts a fresh run: it clears the
 * run-scope inputs and draws a new `manifest_id`; process-scope entries
 * (solver plugins, the binary) survive, since plugins are loaded once per
 * process.
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/solver_status_document.hpp>

namespace gtopt
{

/// Well-known roles of manifest entries (free-form strings are allowed).
namespace manifest_role
{
inline constexpr std::string_view planning_json = "planning_json";
inline constexpr std::string_view config_file = "config_file";
inline constexpr std::string_view system_file = "system_file";
inline constexpr std::string_view pampl = "pampl";
inline constexpr std::string_view input_table = "input_table";
inline constexpr std::string_view aperture_table = "aperture_table";
inline constexpr std::string_view mip_start = "mip_start";
inline constexpr std::string_view basis = "basis";
inline constexpr std::string_view cuts = "cuts";
inline constexpr std::string_view boundary_cuts = "boundary_cuts";
inline constexpr std::string_view state = "state";
inline constexpr std::string_view solver_param_file = "solver_param_file";
inline constexpr std::string_view solver_plugin = "solver_plugin";
inline constexpr std::string_view binary = "binary";
inline constexpr std::string_view data_file = "data_file";
inline constexpr std::string_view model_input = "model_input";
}  // namespace manifest_role

/// Network fingerprint of one stage: the SHA-256 of the
/// canonical network table in physical units (`acpf::network_rows`),
/// the hash gtopt-stability compares before it simulates a block.
struct NetworkFingerprintEntry
{
  int scene_uid {0};
  int phase_uid {0};
  int stage_uid {0};
  std::string network {};  ///< "sha256:<hex>"
  std::size_t buses {0};
  std::size_t ac_lines {0};
  std::size_t dc_lines {0};
  /// zero-impedance AC branches and how this run's AC check treats the
  /// LP's ties (`ac_check_tie_mode`: `merge` or `floor`)
  std::size_t zero_impedance_branches {0};
  std::string zero_impedance_mode {"floor"};
};

/// One file in the manifest.
struct ManifestEntry
{
  std::string role {};
  std::string path {};  ///< as the reader opened it
  std::string abs_path {};  ///< absolute, lexically normal
  std::string variant {};  ///< e.g. "parquet", "csv.zst"
  std::uintmax_t size {0};
  std::string sha256 {};  ///< empty until hashed / when unreadable
  bool process_scope {false};  ///< survives begin_run() (plugins, binary)
};

class RunManifest
{
public:
  static RunManifest& instance();

  RunManifest() = default;
  RunManifest(const RunManifest&) = delete;
  RunManifest& operator=(const RunManifest&) = delete;
  RunManifest(RunManifest&&) = delete;
  RunManifest& operator=(RunManifest&&) = delete;
  ~RunManifest() = default;

  /// Remember argv and the config file of the CLI invocation; taken over
  /// by the next `begin_run()`.
  void stage_cli(std::vector<std::string> argv,
                 const std::filesystem::path& config_file);

  /// Start a new run: drop the run-scope entries, disable, draw a new
  /// manifest id, take over the staged CLI data.
  void begin_run();

  /// Turn hashing on (idempotent): hashes every entry recorded so far and
  /// records the gtopt binary (`enable_inputs` + `record_binary`).
  void enable();
  /// `enable` without the binary, whose hash takes seconds when it has
  /// debug symbols: the cheap input checks can stop the run before it.
  /// @return false when hashing was already on.
  bool enable_inputs();
  /// Record and hash the gtopt binary.  Must run before the policy check
  /// and before anything is written.
  void record_binary();
  [[nodiscard]] bool enabled() const noexcept
  {
    return m_enabled_.load(std::memory_order_acquire);
  }

  /// Record a file the run read.  Cheap when disabled; hashes the file
  /// on the calling thread when enabled.  Duplicate paths (same role) are
  /// recorded once.
  void record_input(std::string_view role,
                    const std::filesystem::path& path,
                    std::string_view variant = {});

  /// Same, process scope (kept across runs: solver plugins).
  void record_process_input(std::string_view role,
                            const std::filesystem::path& path,
                            std::string_view variant = {});

  /// The pre-solve state snapshot (`gtopt_state.json`): its SHA-256 is
  /// the `model_input_hash` of the run.
  void set_model_input(const std::filesystem::path& state_json);
  /// Manifest id found in the input planning's `provenance` (the run this
  /// case was produced from), if any.
  void set_parent_manifest_id(std::string id);
  /// Canonical JSON of the resolved `PlanningOptions`.
  void set_options_json(std::string json);
  void set_solver(std::string name, std::string version);
  /// Fingerprint summaries `(scene, phase) -> hashes JSON object`.
  void set_fingerprint(int scene_uid, int phase_uid, std::string json_object);
  /// Network fingerprint of a stage (keyed by stage uid; the last set
  /// wins).  Written as `"network_fingerprints"`.
  void set_network_fingerprint(NetworkFingerprintEntry entry);
  [[nodiscard]] std::vector<NetworkFingerprintEntry> network_fingerprints()
      const;
  /// The `"policy"` JSON object of the signed run policy (see
  /// run_policy.hpp); empty = no policy (member omitted).
  void set_policy_json(std::string json_object);
  /// The case credential(s) of the run: `case_credential_id` and
  /// the `"case_credential"` JSON object (empty = members omitted).
  void set_case_credential(std::string id, std::string json_object);
  /// The layout the result streams were written in (`per_scene`, or
  /// `per_phase` also after a fallback): `output_partition_effective`.
  void set_output_partition(std::string partition);
  [[nodiscard]] std::string case_credential_id() const;
  /// Fingerprint summaries recorded so far, `(scene, phase) -> JSON`.
  [[nodiscard]] std::map<std::pair<int, int>, std::string> fingerprints() const;

  /// Hash every entry that is still unhashed (no-op when disabled).
  void complete_hashes();

  [[nodiscard]] std::string manifest_id() const;
  [[nodiscard]] std::string model_input_hash() const;
  /// SHA-256 of the options JSON recorded with `set_options_json` (empty
  /// when none).
  [[nodiscard]] std::string options_sha256() const;
  /// Run-configuration signatures (#1103): RFC 8785 SHA-256 of
  /// the `model` options (`model_signature`), of the `model` + `numerical`
  /// options plus the defaults SHA-256 (`result_signature`), and of every
  /// option plus the defaults SHA-256 (`config_signature`).  Empty when
  /// no options were recorded.
  [[nodiscard]] std::string model_signature() const;
  [[nodiscard]] std::string result_signature() const;
  [[nodiscard]] std::string config_signature() const;
  [[nodiscard]] std::vector<ManifestEntry> entries() const;

  /// SHA-256 over the sorted `role \0 abs_path \0 sha256 \n` lines of
  /// every run-scope input: equal for two runs that read the same bytes
  /// from the same places.
  [[nodiscard]] std::string inputs_digest() const;

  /// The `"audit"` reference of solver_status.json (manifest id, file
  /// and model input hash); empty when the manifest is disabled.
  [[nodiscard]] std::optional<RunAuditRef> audit_ref() const;

  /// Serialise the manifest with run status @p status.
  [[nodiscard]] std::string to_json(std::string_view status) const;

  /// Write `<output_dir>/gtopt_manifest.json` (atomic rename).  No-op
  /// (returns empty path) when disabled.
  [[nodiscard]] std::filesystem::path write(
      const std::filesystem::path& output_dir, std::string_view status);

  static constexpr std::string_view file_name = "gtopt_manifest.json";
  static constexpr std::string_view metadata_key = "gtopt.manifest_id";
  static constexpr int format_version = 1;

private:
  void record(std::string_view role,
              const std::filesystem::path& path,
              std::string_view variant,
              bool process_scope);
  void hash_pending();

  mutable std::mutex m_mutex_;
  std::atomic<bool> m_enabled_ {false};
  /// key = role + '\0' + abs_path
  std::map<std::string, ManifestEntry> m_entries_;
  std::string m_manifest_id_;
  std::string m_parent_manifest_id_;
  std::string m_started_at_;
  std::vector<std::string> m_argv_;
  std::vector<std::string> m_staged_argv_;
  std::string m_staged_config_;
  std::string m_cwd_;
  std::string m_model_input_path_;
  std::string m_model_input_hash_;
  std::string m_options_json_;
  std::string m_model_signature_;
  std::string m_result_signature_;
  std::string m_config_signature_;
  std::string m_solver_name_;
  std::string m_solver_version_;
  std::map<std::pair<int, int>, std::string> m_fingerprints_;
  std::map<int, NetworkFingerprintEntry> m_network_fingerprints_;
  std::string m_policy_json_;
  std::string m_case_credential_id_;
  std::string m_output_partition_;
  std::size_t m_output_failures_base_ {0};
  std::size_t m_partial_outputs_base_ {0};
  std::string m_case_credential_json_;
};

/// Convenience: `RunManifest::instance().record_input(...)`.
inline void record_input_file(std::string_view role,
                              const std::filesystem::path& path,
                              std::string_view variant = {})
{
  RunManifest::instance().record_input(role, path, variant);
}

/// `RunManifest::instance().manifest_id()` when the manifest is enabled,
/// empty otherwise: the value of the `gtopt.manifest_id` metadata key.
[[nodiscard]] std::string active_manifest_id();

/// Minimal JSON string escaping (quotes, backslash, control characters).
[[nodiscard]] std::string json_escape_string(std::string_view s);

}  // namespace gtopt
