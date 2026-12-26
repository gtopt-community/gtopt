/**
 * @file      confidential_mode.cpp
 * @brief     Confidential market mode (see confidential_mode.hpp)
 * @date      2026-12-02
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#if GTOPT_USE_ARROW
#  include <arrow/io/interfaces.h>
#endif
#if GTOPT_USE_ARROW
#  include <arrow/io/memory.h>
#endif
#if GTOPT_USE_ARROW
#  include <arrow/result.h>
#endif
#if GTOPT_USE_ARROW
#  include <arrow/status.h>
#endif
#include <fcntl.h>
#include <gtopt/atomic_file.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/cut_audit.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/minisign.hpp>
#include <gtopt/output_cert.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/path_sandbox_arrow.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/platform/file_ops.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/sealed_file.hpp>
#include <gtopt/secure_file.hpp>
#include <gtopt/temp_registry.hpp>
#include <unistd.h>

#ifndef _WIN32
#  include <sys/resource.h>
#  ifdef __linux__
#    include <sys/prctl.h>
#  endif
#endif

namespace gtopt
{

namespace fs = std::filesystem;

ConfidentialMode& ConfidentialMode::instance()
{
  static ConfidentialMode mode;
  return mode;
}

ConfidentialMode::~ConfidentialMode() = default;

void ConfidentialMode::reset()
{
  const std::scoped_lock lock(m_mutex_);
  m_key_.reset();  // SecretKey zeroes its guarded memory
  m_key_file_.clear();
  m_key_source_ = KeySource::none;
  m_keys_dir_.clear();
  m_keys_dir_source_ = KeySource::none;
  m_require_signature_.reset();
  m_require_source_ = KeySource::none;
  m_signer_keys_.reset();
  m_sources_.clear();
  m_extra_recipients_.clear();
  m_output_root_.clear();
  m_encrypt_outputs_.store(false, std::memory_order_release);
  m_audit_sealed_.store(true, std::memory_order_release);
#ifndef _WIN32
  if (m_dumps_saved_) {
    const rlimit rl {
        .rlim_cur = static_cast<rlim_t>(m_saved_core_cur_),
        .rlim_max = static_cast<rlim_t>(m_saved_core_max_),
    };
    (void)::setrlimit(RLIMIT_CORE, &rl);
#  ifdef __linux__
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): C API
    (void)::prctl(PR_SET_DUMPABLE, m_saved_dumpable_, 0, 0, 0);
#  endif
    m_dumps_saved_ = false;
  }
#endif
  m_active_.store(false, std::memory_order_release);
}

void ConfidentialMode::offer_key_file(std::string path, KeySource source)
{
  if (path.empty()) {
    return;
  }
  const std::scoped_lock lock(m_mutex_);
  if (static_cast<int>(source) < static_cast<int>(m_key_source_)) {
    return;
  }
  if (path != m_key_file_) {
    m_key_.reset();
  }
  m_key_file_ = std::move(path);
  m_key_source_ = source;
}

void ConfidentialMode::offer_signer_policy(std::optional<std::string> keys_dir,
                                           std::optional<bool> require,
                                           KeySource source)
{
  const std::scoped_lock lock(m_mutex_);
  if (keys_dir && !keys_dir->empty()
      && static_cast<int>(source) >= static_cast<int>(m_keys_dir_source_))
  {
    if (*keys_dir != m_keys_dir_) {
      m_signer_keys_.reset();
    }
    m_keys_dir_ = std::move(*keys_dir);
    m_keys_dir_source_ = source;
  }
  if (require
      && static_cast<int>(source) >= static_cast<int>(m_require_source_))
  {
    m_require_signature_ = require;
    m_require_source_ = source;
  }
}

void ConfidentialMode::offer_options(const IntegrityOptions& io)
{
  if (io.decrypt_key_file && !io.decrypt_key_file->empty()) {
    offer_key_file(*io.decrypt_key_file, KeySource::option);
  }
  offer_signer_policy(
      io.bidder_keys_dir, io.require_bidder_signature, KeySource::option);
}

std::expected<std::string, std::string> ConfidentialMode::verify_signer(
    const fs::path& sealed_path, std::span<const unsigned char> ciphertext)
{
  auto sig_path = sealed_path;
  sig_path += ".minisig";
  std::string keys_dir;
  bool require = true;
  {
    const std::scoped_lock lock(m_mutex_);
    keys_dir = m_keys_dir_;
    require = m_require_signature_.value_or(true);
  }
  std::error_code ec;
  if (!fs::exists(sig_path, ec)) {
    if (require) {
      return std::unexpected(std::format(
          "sealed input {}: unsigned (no {}); every sealed input must be "
          "signed by a key of integrity_options.bidder_keys_dir "
          "(require_bidder_signature)",
          sealed_path.string(),
          sig_path.filename().string()));
    }
    SPDLOG_WARN(
        "sealed input {} is unsigned (require_bidder_signature = false)",
        sealed_path.string());
    return std::string {};
  }
  if (keys_dir.empty()) {
    return std::unexpected(
        std::format("sealed input {}: signed, but no signer allow-list (set "
                    "--bidder-keys-dir or integrity_options.bidder_keys_dir)",
                    sealed_path.string()));
  }
  std::vector<MinisignPublicKey> keys;
  {
    const std::scoped_lock lock(m_mutex_);
    if (!m_signer_keys_) {
      auto loaded = cuts::load_trusted_cut_keys(keys_dir);
      if (!loaded) {
        return std::unexpected(
            std::format("bidder_keys_dir {}: {}", keys_dir, loaded.error()));
      }
      m_signer_keys_ = std::move(*loaded);
    }
    keys = *m_signer_keys_;
  }
  if (keys.empty()) {
    return std::unexpected(std::format(
        "sealed input {}: no signer key (*.pub) in bidder_keys_dir {}",
        sealed_path.string(),
        keys_dir));
  }
  auto text = read_file_nofollow(sig_path, 4096);
  if (!text) {
    return std::unexpected(
        std::format("sealed input {}: {}", sealed_path.string(), text.error()));
  }
  auto sig = parse_minisign_signature(text->content);
  if (!sig) {
    return std::unexpected(std::format("sealed input {}: signature {}: {}",
                                       sealed_path.string(),
                                       sig_path.filename().string(),
                                       sig.error()));
  }
  const std::string_view message {
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
      reinterpret_cast<const char*>(ciphertext.data()),
      ciphertext.size()};
  auto ok = verify_minisign(message, *sig, keys);
  if (!ok) {
    return std::unexpected(
        std::format("sealed input {}: signature {} (key id {}) rejected: {}",
                    sealed_path.string(),
                    sig_path.filename().string(),
                    sig->key_id_hex(),
                    ok.error()));
  }
  return ok->key_id;
}

std::optional<std::string> ConfidentialMode::key_file() const
{
  const std::scoped_lock lock(m_mutex_);
  if (m_key_file_.empty()) {
    return std::nullopt;
  }
  return m_key_file_;
}

std::expected<void, std::string> ConfidentialMode::enter()
{
  if (active()) {
    return {};
  }
  // Debug / trace logging could print values: refused, never lowered
  // silently.
  if (spdlog::get_level() < spdlog::level::info
      || (spdlog::default_logger()
          && spdlog::default_logger()->level() < spdlog::level::info))
  {
    return std::unexpected(std::string {
        "confidential market mode (sealed inputs): debug / trace logging "
        "(-v/--verbose, SPDLOG_LEVEL=debug|trace, -T/--trace-log) is not "
        "allowed"});
  }
#ifdef _WIN32
  // Not ported (docs/design/windows-port.md, M6): nothing here keeps the
  // decrypted offers out of a crash dump (WER), so refuse instead of
  // running with the protection silently missing.
  return std::unexpected(std::string {
      "confidential market mode (sealed inputs) is not available on Windows "
      "yet: crash dumps cannot be disabled (docs/design/windows-port.md, "
      "milestone M6)"});
#else
  const std::scoped_lock lock(m_mutex_);
  // Intentional exception to the "core dumps always on" rule: a core of a
  // confidential run holds the decrypted offers.
  rlimit rl {};
  if (::getrlimit(RLIMIT_CORE, &rl) == 0) {
    m_saved_core_cur_ = static_cast<unsigned long long>(rl.rlim_cur);
    m_saved_core_max_ = static_cast<unsigned long long>(rl.rlim_max);
    const rlimit zero {.rlim_cur = 0, .rlim_max = rl.rlim_max};
    (void)::setrlimit(RLIMIT_CORE, &zero);
    m_dumps_saved_ = true;
  }
#  ifdef __linux__
  // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): prctl is a C API
  m_saved_dumpable_ = ::prctl(PR_GET_DUMPABLE, 0, 0, 0, 0);
  (void)::prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
  // NOLINTEND(cppcoreguidelines-pro-type-vararg)
#  endif
  m_active_.store(true, std::memory_order_release);
  SPDLOG_WARN(
      "confidential market mode: sealed inputs in use; core dumps, model "
      "files, solver log files and value diagnostics are disabled");
  return {};
#endif
}

std::expected<std::shared_ptr<seal::PlainBuffer>, std::string>
ConfidentialMode::open_sealed(const fs::path& sealed_path,
                              std::string_view role,
                              std::string_view manifest_role,
                              std::string_view variant,
                              std::size_t max_bytes)
{
  if (auto ok = sandbox_check(sealed_path, SandboxAccess::read); !ok) {
    return std::unexpected(ok.error());
  }
  if (auto e = enter(); !e) {
    return std::unexpected(std::move(e.error()));
  }
  {
    const std::scoped_lock lock(m_mutex_);
    if (!m_key_) {
      if (m_key_file_.empty()) {
        return std::unexpected(std::format(
            "sealed input {}: no decrypt key (use --decrypt-key-file, ${} "
            "or integrity_options.decrypt_key_file)",
            sealed_path.string(),
            kDecryptKeyFileEnv));
      }
      auto key = seal::load_secret_key_file(m_key_file_);
      if (!key) {
        return std::unexpected(std::move(key.error()));
      }
      m_key_ = std::make_unique<seal::SecretKey>(std::move(*key));
    }
  }
  auto bytes = seal::read_sealed_file(sealed_path, max_bytes);
  if (!bytes) {
    return std::unexpected(std::format(
        "sealed input {}: {}", sealed_path.string(), bytes.error()));
  }
  // Sender authentication before any decryption: the signature covers
  // the ciphertext (and so the role and the recipients in its header).
  auto signer = verify_signer(sealed_path, *bytes);
  if (!signer) {
    return std::unexpected(std::move(signer.error()));
  }
  std::string key_id;
  std::expected<std::shared_ptr<seal::PlainBuffer>, std::string> plain;
  {
    const std::scoped_lock lock(m_mutex_);
    key_id = m_key_->key_id();
    plain = seal::open(*bytes, role, *m_key_);
  }
  if (!plain) {
    return std::unexpected(std::format(
        "sealed input {}: {}", sealed_path.string(), plain.error()));
  }
  record_input_file(
      manifest_role, sealed_path, std::format("{}+gtseal:{}", variant, key_id));
  {
    const std::scoped_lock lock(m_mutex_);
    m_sources_.push_back({
        .role = std::string {role},
        .path = sealed_path.string(),
        .key_id = key_id,
        .signer_key_id = *signer,
    });
  }
  SPDLOG_INFO("  opened sealed input {} (role {}, key id {}, signer {})",
              sealed_path.string(),
              role,
              key_id,
              signer->empty() ? std::string {"none"} : *signer);
  return plain;
}

std::vector<SealedSource> ConfidentialMode::sources() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_sources_;
}

std::expected<void, std::string> ConfidentialMode::configure_outputs(
    const PlanningOptions& options, fs::path output_root)
{
  const auto& io = options.integrity_options;
  const auto audit = io.confidential_audit.value_or(
      DefaultRef<std::string> {"integrity", "confidential-audit"});
  if (audit != "sealed" && audit != "omit") {
    return std::unexpected(std::format(
        "integrity_options.confidential_audit '{}': expected sealed or omit",
        audit));
  }
  std::vector<seal::PublicKey> extra;
  for (const auto& f : io.seal_recipients) {
    auto pk = seal::load_public_key_file(f);
    if (!pk) {
      return std::unexpected(
          std::format("integrity_options.seal_recipients: {}", pk.error()));
    }
    extra.push_back(*pk);
  }
  if (io.encrypt_outputs.value_or(
          DefaultRef<Bool> {"integrity", "encrypt-outputs"})
      && !active())
  {
    return std::unexpected(
        std::string {"Invalid options: integrity_options.encrypt_outputs needs "
                     "confidential market mode "
                     "(a sealed input and its decrypt key)"});
  }
  const std::scoped_lock lock(m_mutex_);
  if (extra.size() + 1 > seal::max_recipients) {
    return std::unexpected(
        std::format("integrity_options.seal_recipients: at most {} keys",
                    seal::max_recipients - 1));
  }
  m_extra_recipients_ = std::move(extra);
  m_output_root_ = std::move(output_root);
  m_audit_sealed_.store(audit == "sealed", std::memory_order_release);
  m_publish_requirement_dual_.store(
      options.reserve_market_options.publish_requirement_dual.value_or(
          DefaultRef<Bool> {"reserve-market", "publish-requirement-dual"}),
      std::memory_order_release);
  m_encrypt_outputs_.store(io.encrypt_outputs.value_or(DefaultRef<Bool> {
                               "integrity", "encrypt-outputs"}),
                           std::memory_order_release);
  if (encrypt_outputs()) {
    SPDLOG_INFO("  confidential mode: every output is sealed to {} key(s)",
                m_extra_recipients_.size() + 1);
  }
  return {};
}

bool price_revealing_output(std::string_view class_name,
                            std::string_view field_stem,
                            bool publish_requirement_dual) noexcept
{
  const auto us = field_stem.rfind('_');
  if (us == std::string_view::npos) {
    return false;
  }
  const auto field = field_stem.substr(0, us);
  const auto kind = field_stem.substr(us + 1);
  if (kind == "cost") {
    return true;  // reduced costs: c_j − Σ duals·a_ij, any row
  }
  if (kind == "dual") {
    if (class_name == "Bus" || class_name == "Line") {
      return false;  // energy LMPs (public) and their differences
    }
    // The requirement duals are public only on request.
    return !(publish_requirement_dual && class_name == "ReserveZone"
             && (field == "urequirement" || field == "drequirement"));
  }
  if (kind == "sol" && class_name == "ReserveMarket") {
    if (field == "payment" || field == "payment_total") {
      return true;
    }
    return field == "clearing_price" && !publish_requirement_dual;
  }
  return false;
}

std::optional<std::pair<std::string, std::string>> output_class_field(
    const fs::path& rel)
{
  std::vector<std::string> parts;
  for (const auto& c : rel) {
    parts.push_back(c.string());
  }
  // Parquet: `…/<Class>/<stem>.parquet/scene=N/phase=M/part.parquet` —
  // the first `.parquet` DIRECTORY (a cascade level may prefix `L1_x/`).
  for (std::size_t i = 1; i + 1 < parts.size(); ++i) {
    if (parts[i].ends_with(".parquet")) {
      auto stem = parts[i];
      stem.resize(stem.size() - std::string_view {".parquet"}.size());
      return std::pair {parts[i - 1], std::move(stem)};
    }
  }
  if (parts.size() < 2) {
    return std::nullopt;
  }
  // CSV: `…/<Class>/<stem>_s<N>_p<M>.csv[.zst|.gz|…]` (`per_phase`) or
  // `…/<Class>/<stem>_s<N>.csv[…]` (`output_partition = per_scene`).
  auto name = parts.back();
  if (const auto dot = name.find('.'); dot != std::string::npos) {
    name.resize(dot);
  }
  const auto digits_before = [&](std::size_t end, char tag) -> std::size_t
  {
    std::size_t b = end;
    while (b > 0 && name[b - 1] >= '0' && name[b - 1] <= '9') {
      --b;
    }
    if (b == end || b < 2 || name[b - 1] != tag || name[b - 2] != '_') {
      return std::string::npos;
    }
    return b - 2;
  };
  if (const auto p = digits_before(name.size(), 'p'); p != std::string::npos) {
    if (const auto s = digits_before(p, 's'); s != std::string::npos) {
      name.resize(s);
    }
  } else if (const auto s = digits_before(name.size(), 's');
             s != std::string::npos)
  {
    name.resize(s);
  }
  return std::pair {parts[parts.size() - 2], std::move(name)};
}

ConfidentialMode::OutputPolicy ConfidentialMode::output_policy(
    const fs::path& p) const
{
  if (!active()) {
    return OutputPolicy::plain;
  }
  constexpr std::string_view prefix = "output:";
  const auto role = output_role(p);
  const fs::path rel {role.substr(prefix.size())};
  if (run_metadata_output(rel)) {
    return OutputPolicy::plain;
  }
  if (encrypt_outputs()) {
    return OutputPolicy::sealed;
  }
  const auto cf = output_class_field(rel);
  if (!cf
      || !price_revealing_output(
          cf->first,
          cf->second,
          m_publish_requirement_dual_.load(std::memory_order_acquire)))
  {
    return OutputPolicy::plain;
  }
  return audit_sealed() ? OutputPolicy::sealed : OutputPolicy::omitted;
}

bool run_metadata_output(const fs::path& rel)
{
  const auto name = rel.lexically_normal().generic_string();
  return name == "solution.csv" || name == "pricing.csv";
}

std::vector<seal::PublicKey> ConfidentialMode::recipients() const
{
  const std::scoped_lock lock(m_mutex_);
  std::vector<seal::PublicKey> out;
  if (m_key_) {
    out.push_back(m_key_->public_key());
  }
  out.insert(out.end(), m_extra_recipients_.begin(), m_extra_recipients_.end());
  return out;
}

std::string ConfidentialMode::output_role(const fs::path& p) const
{
  fs::path root;
  {
    const std::scoped_lock lock(m_mutex_);
    root = m_output_root_;
  }
  auto rel = p.lexically_normal();
  if (!root.empty()) {
    auto r = p.lexically_normal().lexically_relative(root.lexically_normal());
    if (!r.empty() && !r.string().starts_with("..")) {
      rel = std::move(r);
    }
  }
  return std::format("output:{}", rel.generic_string());
}

std::expected<fs::path, std::string> ConfidentialMode::write_sealed(
    const fs::path& path, std::string_view plain) const
{
  const auto keys = recipients();
  if (keys.empty()) {
    return std::unexpected(std::string {"no seal recipient (no decrypt key)"});
  }
  // The sealing API takes bytes; the text is reinterpreted, not copied.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  const auto* first = reinterpret_cast<const unsigned char*>(plain.data());
  const std::span<const unsigned char> bytes {first, plain.size()};
  auto sealed = seal::seal(bytes, output_role(path), keys);
  if (!sealed) {
    return std::unexpected(std::move(sealed.error()));
  }
  auto target = path;
  target += seal::file_suffix;
  // Atomic: a full disk never leaves a truncated sealed
  // file; the certificate entry is recorded only after the commit.
  if (auto w = fio::write_output_bytes(
          target,
          std::string_view {
              // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
              reinterpret_cast<const char*>(sealed->data()),
              sealed->size()},
          fio::FileClass::critical);
      !w)
  {
    return std::unexpected(w.error().message());
  }
  return target;
}

bool confidential_mode_active() noexcept
{
  return ConfidentialMode::instance().active();
}

std::string confidential_value(double value)
{
  if (confidential_mode_active()) {
    return std::string {kRedacted};
  }
  return std::format("{}", value);
}

std::string confidential_value(double value, int significant)
{
  if (confidential_mode_active()) {
    return std::string {kRedacted};
  }
  // Runtime precision: vformat (the nested replacement field is not
  // checked at compile time by every standard library).
  return std::vformat("{:.{}g}", std::make_format_args(value, significant));
}

std::expected<void, std::string> check_confidential_options(
    const PlanningOptions& options, bool lp_file_requested, bool trace_log)
{
  if (!confidential_mode_active()) {
    return {};
  }
  std::vector<std::string> bad;
  if (options.lp_debug.value_or(DefaultRef<Bool> {"planning", "lp-debug"})) {
    bad.emplace_back("lp_debug / --lp-debug (model files)");
  }
  if (options.lp_error.value_or(DefaultRef<Bool> {"planning", "lp-error"})) {
    bad.emplace_back("lp_error (error model files)");
  }
  if (options.lp_only.value_or(DefaultRef<Bool> {"planning", "lp-only"})) {
    bad.emplace_back("lp_only / --lp-only");
  }
  if (lp_file_requested) {
    bad.emplace_back("--lp-file (LP / MPS export)");
  }
  if (options.lp_scales.has_value()) {
    bad.emplace_back("lp_scales / --lp-scales");
  }
  const auto& io = options.integrity_options;
  if (io.fingerprint_level.value_or(
          DefaultRef<Int> {"integrity", "fingerprint-level"})
      >= 2)
  {
    bad.emplace_back(
        "integrity_options.fingerprint_level >= 2 (value digests)");
  }
  if (io.deterministic.value_or(
          DefaultRef<Bool> {"integrity", "deterministic"}))
  {
    bad.emplace_back(
        "integrity_options.deterministic / --deterministic (implies value "
        "fingerprints)");
  }
  if (options.method.value_or(DefaultRef<MethodType> {"planning", "method"})
      != MethodType::monolithic)
  {
    // SDDP / cascade publish per-iteration bounds (logs, solver_status,
    // convergence files) and cut intercepts: the objective with its
    // offer-cost term.  The market settlement is monolithic anyway.
    bad.emplace_back(
        "method sddp / cascade (iteration bounds and cuts carry the "
        "objective)");
  }
  if (options.sddp_options.fcut_log.value_or(
          DefaultRef<Bool> {"sddp", "fcut-log"}))
  {
    bad.emplace_back("sddp_options.fcut_log / --fcut-log");
  }
  const auto solver_logs = [&bad](const SolverOptions& so, std::string_view w)
  {
    if (so.log_mode.value_or(DefaultRef<SolverLogMode> {"solver", "log-mode"})
        != SolverLogMode::nolog)
    {
      bad.emplace_back(std::format("{}.log_mode (solver log files)", w));
    }
    if (so.log_level > 0) {
      bad.emplace_back(std::format("{}.log_level > 0 (solver echo)", w));
    }
  };
  solver_logs(options.solver_options, "solver_options");
  if (const auto& so = options.sddp_options.forward_solver_options) {
    solver_logs(*so, "sddp_options.forward_solver_options");
  }
  if (const auto& so = options.sddp_options.backward_solver_options) {
    solver_logs(*so, "sddp_options.backward_solver_options");
  }
  if (const auto& so = options.monolithic_options.solver_options) {
    solver_logs(*so, "monolithic_options.solver_options");
  }
  if (trace_log) {
    bad.emplace_back("--trace-log");
  }
  if (spdlog::get_level() < spdlog::level::info) {
    bad.emplace_back("debug / trace log level");
  }
  if (bad.empty()) {
    return {};
  }
  std::string list;
  for (const auto& b : bad) {
    list += std::format("\n  - {}", b);
  }
  return std::unexpected(std::format(
      "confidential market mode (sealed inputs): these options would write "
      "offer data and are refused:{}",
      list));
}

void redact_confidential_options(PlanningOptions& options)
{
  if (!confidential_mode_active()) {
    return;
  }
  options.reserve_market_options.delta_array.clear();
  options.reserve_market_options.delta_table.reset();
}

ConfidentialSplit split_confidential(Planning& planning)
{
  ConfidentialSplit out;
  if (!confidential_mode_active()) {
    return out;
  }
  auto& rmo = planning.options.reserve_market_options;
  auto& markets = planning.system.reserve_market_array;
  if (markets.empty() && rmo.delta_array.empty() && !rmo.delta_table) {
    return out;
  }
  Planning part;
  part.options.reserve_market_options.delta_array = std::move(rmo.delta_array);
  part.options.reserve_market_options.delta_table = std::move(rmo.delta_table);
  part.system.reserve_market_array = std::move(markets);
  rmo.delta_array.clear();
  rmo.delta_table.reset();
  markets.clear();
  out.any = true;
  out.confidential_json = planning_to_json_string(part);
  return out;
}

// ── Sealed output stream ───────────────────────────────────────────────

namespace
{

#if GTOPT_USE_ARROW
/// arrow OutputStream that seals every byte into @p inner (the file);
/// the plaintext only ever sits in the writer's guarded chunk buffer.
class SealingOutputStream final : public arrow::io::OutputStream
{
public:
  SealingOutputStream(std::shared_ptr<arrow::io::OutputStream> inner,
                      seal::SealWriter writer)
      : m_inner_(std::move(inner))
      , m_writer_(std::move(writer))
  {
  }
  SealingOutputStream(const SealingOutputStream&) = delete;
  SealingOutputStream& operator=(const SealingOutputStream&) = delete;
  SealingOutputStream(SealingOutputStream&&) = delete;
  SealingOutputStream& operator=(SealingOutputStream&&) = delete;
  ~SealingOutputStream() override
  {
    if (!m_closed_) {
      (void)SealingOutputStream::Close();
    }
  }

  arrow::Status Init()
  {
    const auto& h = m_writer_.header();
    return m_inner_->Write(h.data(), static_cast<std::int64_t>(h.size()));
  }

  arrow::Status Close() override
  {
    if (m_closed_) {
      return arrow::Status::OK();
    }
    m_closed_ = true;
    m_buf_.clear();
    m_writer_.finish(m_buf_);
    ARROW_RETURN_NOT_OK(m_inner_->Write(
        m_buf_.data(), static_cast<std::int64_t>(m_buf_.size())));
    return m_inner_->Close();
  }
  [[nodiscard]] bool closed() const override { return m_closed_; }
  [[nodiscard]] arrow::Result<std::int64_t> Tell() const override
  {
    return m_pos_;
  }
  arrow::Status Write(const void* data, std::int64_t nbytes) override
  {
    if (m_closed_) {
      return arrow::Status::Invalid("sealed output stream is closed");
    }
    m_buf_.clear();
    m_writer_.update(
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        {reinterpret_cast<const unsigned char*>(data),
         static_cast<std::size_t>(nbytes)},
        m_buf_);
    m_pos_ += nbytes;
    if (m_buf_.empty()) {
      return arrow::Status::OK();
    }
    return m_inner_->Write(m_buf_.data(),
                           static_cast<std::int64_t>(m_buf_.size()));
  }
  using arrow::io::OutputStream::Write;

private:
  std::shared_ptr<arrow::io::OutputStream> m_inner_;
  seal::SealWriter m_writer_;
  std::vector<unsigned char> m_buf_ {};
  std::int64_t m_pos_ {0};
  bool m_closed_ {false};
};
#else
/// OutputSink that seals every byte into @p inner (the file); the
/// plaintext only ever sits in the writer's guarded chunk buffer (the
/// no-Arrow twin of the stream above).
class SealingOutputStream final : public OutputSink
{
public:
  SealingOutputStream(OutputStreamPtr inner, seal::SealWriter writer)
      : m_inner_(std::move(inner))
      , m_writer_(std::move(writer))
  {
  }
  SealingOutputStream(const SealingOutputStream&) = delete;
  SealingOutputStream& operator=(const SealingOutputStream&) = delete;
  SealingOutputStream(SealingOutputStream&&) = delete;
  SealingOutputStream& operator=(SealingOutputStream&&) = delete;
  ~SealingOutputStream() override
  {
    if (!m_closed_) {
      if (const auto closed = SealingOutputStream::close(); !closed) {
        SPDLOG_WARN("confidential: closing a sealed output failed: {}",
                    closed.error());
      }
    }
  }

  auto init() -> std::expected<void, std::string>
  {
    return m_inner_->write(char_view(m_writer_.header()));
  }

  auto close() -> std::expected<void, std::string> override
  {
    if (m_closed_) {
      return {};
    }
    m_closed_ = true;
    m_buf_.clear();
    m_writer_.finish(m_buf_);
    if (auto w = m_inner_->write(char_view(m_buf_)); !w) {
      return w;
    }
    return m_inner_->close();
  }
  [[nodiscard]] auto closed() const noexcept -> bool override
  {
    return m_closed_;
  }
  void abort() noexcept override
  {
    m_closed_ = true;
    if (m_inner_) {
      m_inner_->abort();
    }
  }
  auto write(std::string_view bytes)
      -> std::expected<void, std::string> override
  {
    if (m_closed_) {
      return std::unexpected(std::string {"sealed output stream is closed"});
    }
    m_buf_.clear();
    m_writer_.update(
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        {reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()},
        m_buf_);
    if (m_buf_.empty()) {
      return {};
    }
    return m_inner_->write(char_view(m_buf_));
  }

private:
  /// A sealed byte buffer viewed as chars for the sink.
  [[nodiscard]] static auto char_view(
      std::span<const unsigned char> bytes) noexcept -> std::string_view
  {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
  }

  OutputStreamPtr m_inner_;
  seal::SealWriter m_writer_;
  std::vector<unsigned char> m_buf_ {};
  bool m_closed_ {false};
};
#endif

}  // namespace

namespace
{

[[nodiscard]] StagedOutputPolicy conf_staged_policy(std::string_view path,
                                                    bool confidential)
{
  const auto& mode = ConfidentialMode::instance();
  auto policy = mode.output_policy(fs::path {path});
  if (confidential && mode.active()) {
    policy = mode.audit_sealed() ? ConfidentialMode::OutputPolicy::sealed
                                 : ConfidentialMode::OutputPolicy::omitted;
  }
  switch (policy) {
    case ConfidentialMode::OutputPolicy::sealed:
      return StagedOutputPolicy::sealed;
    case ConfidentialMode::OutputPolicy::omitted:
      return StagedOutputPolicy::omitted;
    case ConfidentialMode::OutputPolicy::plain:
      break;
  }
  return StagedOutputPolicy::plain;
}

[[nodiscard]] std::expected<OutputStreamPtr, std::string> conf_seal_stream(
    OutputStreamPtr inner, std::string_view plain_path)
{
  const auto& mode = ConfidentialMode::instance();
  auto writer = seal::SealWriter::start(mode.output_role(fs::path {plain_path}),
                                        mode.recipients());
  if (!writer) {
    return std::unexpected(std::move(writer.error()));
  }
  auto stream = std::make_shared<SealingOutputStream>(std::move(inner),
                                                      std::move(*writer));
#if GTOPT_USE_ARROW
  if (const auto st = stream->Init(); !st.ok()) {
    return std::unexpected(st.ToString());
  }
#else
  if (auto st = stream->init(); !st) {
    return std::unexpected(std::move(st.error()));
  }
#endif
  return stream;
}

[[nodiscard]] bool conf_force_anonymous() noexcept
{
  return ConfidentialMode::instance().active();
}

constexpr OutputSealHook k_conf_seal_hook {
    .policy = conf_staged_policy,
    .sealed_suffix = seal::file_suffix,
    .seal = conf_seal_stream,
    .force_anonymous = conf_force_anonymous,
};

/// Installed before `main`: the staged-output layer (gtopt_core) asks
/// the confidential mode through it.  The mode can only be active in a
/// process that links this object, so a missing hook means plain.
[[maybe_unused]] const bool k_conf_seal_hook_installed = [] noexcept
{
  set_output_seal_hook(&k_conf_seal_hook);
  return true;
}();

}  // namespace

std::expected<fs::path, std::string> write_output_text(const fs::path& path,
                                                       std::string_view text)
{
  const auto& mode = ConfidentialMode::instance();
  switch (mode.output_policy(path)) {
    case ConfidentialMode::OutputPolicy::sealed:
      return mode.write_sealed(path, text);
    case ConfidentialMode::OutputPolicy::omitted:
      return path;
    case ConfidentialMode::OutputPolicy::plain:
      break;
  }
  // Atomic: the close / flush error of the former
  // ofstream was never checked and the file was truncated in place.
  if (auto w = fio::write_output_bytes(path, text, fio::FileClass::critical);
      !w)
  {
    return std::unexpected(w.error().message());
  }
  return path;
}

}  // namespace gtopt
