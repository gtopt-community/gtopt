/**
 * @file      nlp_registry.hpp
 * @brief     Registry of runtime-loaded NLP plugins (`libgtopt_nlp_*.so`)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The NLP counterpart of `SolverRegistry`: the same search path
 * ($GTOPT_PLUGIN_DIR, <exe>/../lib/gtopt/plugins, <exe>/plugins,
 * <exe>/../plugins, <exe>, /usr/local/lib/gtopt/plugins), the same
 * integrity checks before / after dlopen (world-writable location,
 * build-id manifest, build tag, under the effective `--plugin-check`
 * mode), an ABI check, and a probe solve of a 2-variable NLP the first
 * time a backend is created.  A refused or failing plugin is recorded in
 * `load_errors()` and never used.
 */

#pragma once

#include <filesystem>
#include <memory>
#include <mutex>
#include <ostream>
#include <string>
#include <vector>

#include <gtopt/nlp_backend.hpp>

namespace gtopt
{

class NlpRegistry
{
public:
  [[nodiscard]] static NlpRegistry& instance();

  /// The directories the registry scans when it is built (once per
  /// process): the sealed install's directory in sealed mode, else the
  /// closed-by-default path shared with the LP solver and sparse-LU
  /// registries (`closed_plugin_search_dirs`).
  [[nodiscard]] static std::vector<std::filesystem::path> search_dirs();

  /// Scan `dir` for `libgtopt_nlp_*.so` (no dlopen).
  void discover_plugins(const std::filesystem::path& dir);
  /// Names of the usable NLP backends (loads and probes every plugin).
  [[nodiscard]] std::vector<std::string> available();
  [[nodiscard]] bool has(const std::string& name);
  /// A new backend instance (nullptr when unavailable: see load_errors()).
  [[nodiscard]] std::unique_ptr<NlpBackend> create(const std::string& name);
  [[nodiscard]] std::vector<std::string> load_errors() const;
  [[nodiscard]] std::vector<std::string> searched_directories() const;

  NlpRegistry(const NlpRegistry&) = delete;
  NlpRegistry& operator=(const NlpRegistry&) = delete;
  NlpRegistry(NlpRegistry&&) = delete;
  NlpRegistry& operator=(NlpRegistry&&) = delete;
  ~NlpRegistry();

private:
  NlpRegistry();
  struct Plugin;
  void load_pending();
  bool load(const std::filesystem::path& path);
  bool probe(Plugin& plugin, const std::string& name);

  mutable std::mutex m_mutex_;
  std::vector<std::filesystem::path> m_pending_;
  std::vector<std::string> m_searched_;
  std::vector<std::string> m_errors_;
  std::vector<std::unique_ptr<Plugin>> m_plugins_;
};

/// Outcome of the validation probe of one NLP backend (see
/// `probe_nlp_backend`).
struct NlpProbeResult
{
  bool ok {false};
  std::string why {};  ///< diagnostic when !ok
  std::string version {};
};

/// Create backend @p name with @p create and solve the probe NLP.  A
/// third-party plugin may throw (option errors, bad_alloc): any exception
/// is a failed probe here, never an exception out of the registry.
[[nodiscard]] NlpProbeResult probe_nlp_backend(
    NlpBackend* (*create)(const char*), const std::string& name) noexcept;

/// The "Available NLP solvers" block of `gtopt --solvers` (kind nlp).
void print_nlp_solvers(std::ostream& out);

}  // namespace gtopt
