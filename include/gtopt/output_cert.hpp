/**
 * @file      output_cert.hpp
 * @brief     Opt-in output certificate `gtopt_output.cert.json` (+ .minisig)
 * @date      2026-12-01
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One JSON document in the output directory that ties the outputs of a
 * run to its inputs and its code: the case credential id and signature
 * state, the input hashes the run manifest / credential already
 * computed, the gtopt version and the GNU build-ids of the binary and the
 * solver plugins, the solver, the resolved options hash, the LP
 * fingerprint roots, the solver status / objective / bounds, and the
 * SHA-256 of every output file with an `outputs_digest`.  Optionally
 * signed (minisign Ed25519) with `integrity_options.output_sign_key` /
 * `$GTOPT_OUTPUT_SIGN_KEY`; without a key it is written unsigned and says
 * so.
 *
 * Cheap by construction: the Parquet / CSV outputs of the output context
 * are hashed while they are written (a hashing Arrow output stream);
 * any other output file is hashed once after the run only in the `full`
 * security tier (small control files -- JSON / CSV under 1 MiB -- always),
 * and recorded as `skipped` in the `light` tier.  Nothing input-side is
 * re-hashed.
 *
 * Off unless activated (docs/design/integrity.md, "Activation"):
 * `integrity_options.output_cert = on`, `--output-cert`, or implied by
 * `integrity_options.manifest = true` / `input_verify = strict`; an
 * explicit `off` always wins.
 */

#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace arrow::io
{
class OutputStream;
}  // namespace arrow::io

namespace gtopt
{
struct IntegrityOptions;
}  // namespace gtopt

namespace gtopt::output_cert
{

inline constexpr std::string_view file_name = "gtopt_output.cert.json";
inline constexpr std::string_view cert_format = "gtopt-output-certificate";
inline constexpr int cert_format_version = 1;
inline constexpr std::string_view sign_key_env = "GTOPT_OUTPUT_SIGN_KEY";
/// Small control files (JSON / CSV) under this size are hashed post hoc
/// in every tier.
inline constexpr std::uintmax_t small_file_bytes = 1U << 20U;

/// Whether the certificate is on: explicit `output_cert` (`on` / `off`)
/// wins; unset = on when the manifest is on or `input_verify = strict`.
[[nodiscard]] bool resolve_output_cert(const IntegrityOptions& integrity);

/// Streaming SHA-256 of the files the run writes.
class OutputHashRegistry
{
public:
  static OutputHashRegistry& instance();

  struct Entry
  {
    std::string sha256 {};
    std::uint64_t size {0};
  };

  void reset(bool active);
  [[nodiscard]] bool active() const;
  void record(const std::filesystem::path& path,
              std::string sha256,
              std::uint64_t size);
  /// `absolute normal path -> entry`.
  [[nodiscard]] std::map<std::string, Entry> entries() const;

private:
  mutable std::mutex m_mutex_;
  bool m_active_ {false};
  std::map<std::string, Entry> m_entries_;
};

/// Wrap @p inner so every byte written is hashed; the digest is recorded
/// in the registry when the stream is closed (or destroyed).  Returns
/// @p inner unchanged when the registry is inactive.
[[nodiscard]] std::shared_ptr<arrow::io::OutputStream> hashing_stream(
    std::shared_ptr<arrow::io::OutputStream> inner,
    const std::filesystem::path& path);

/// What the runner knows about the run.
struct RunInfo
{
  std::string status {};  ///< manifest status (optimal, partial, ...)
  std::string method {};
  std::string solver_name {};
  std::string solver_version {};
  /// Resolved planning options as JSON; the certificate embeds their
  /// RFC 8785 canonical form and its SHA-256 (`run.options_sha256`).
  std::string options_json {};
  /// `(scene, phase) -> {structural, values_exact}` of the built cells.
  std::map<std::pair<int, int>, std::pair<std::string, std::string>>
      fingerprints {};
  /// The run's log directory: its `*.log` files are still being written
  /// when the certificate is made, so they are listed in
  /// `outputs.skipped`, never hashed.
  std::string log_directory {};
};

/// GNU build-id (hex) of every loaded ELF object whose path contains
/// @p needle (empty needle = the main executable only).
[[nodiscard]] std::vector<std::pair<std::string, std::string>> loaded_build_ids(
    std::string_view needle);

/// Write `<out_dir>/gtopt_output.cert.json` (and `.minisig` when a key
/// is configured).  @p full = security tier full (post-hoc hashes of the
/// unstreamed large files).  @p sign_key = path of the minisign secret
/// key (empty: `$GTOPT_OUTPUT_SIGN_KEY`, else unsigned).
[[nodiscard]] std::expected<std::filesystem::path, std::string>
write_certificate(const std::filesystem::path& out_dir,
                  const RunInfo& run,
                  bool full,
                  const std::string& sign_key);

}  // namespace gtopt::output_cert
