/**
 * @file      output_cert.cpp
 * @brief     Opt-in output certificate (`gtopt_output.cert.json`)
 * @date      2026-12-01
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Python twin (verifier): `scripts/gtopt_check_fingerprint/_case.py`
 * (`gtopt-case verify-output`).
 */

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <optional>
#include <ranges>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>

#include <arrow/buffer.h>
#include <arrow/io/interfaces.h>
#include <daw/json/daw_json_link.h>
#include <gtopt/attestation.hpp>
#include <gtopt/build_info.hpp>
#include <gtopt/case_credential.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/integrity_options.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/minisign.hpp>
#include <gtopt/output_cert.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/sha256.hpp>
#include <spdlog/spdlog.h>

#ifdef __linux__
#  include <elf.h>
#  include <link.h>
#endif
#ifndef _WIN32
#  include <unistd.h>
#endif

namespace gtopt::output_cert
{

namespace
{

namespace fs = std::filesystem;

[[nodiscard]] std::string q(std::string_view s)
{
  return std::format("\"{}\"", json_escape_string(s));
}

[[nodiscard]] std::string absolute_normal(const fs::path& path)
{
  std::error_code ec;
  const auto abs = fs::absolute(path, ec);
  return (ec ? path : abs).lexically_normal().string();
}

[[nodiscard]] std::optional<std::string> read_text(const fs::path& p)
{
  const std::ifstream in(p, std::ios::binary);
  if (!in) {
    return std::nullopt;
  }
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

#ifndef _WIN32
/// Read everything from the inherited descriptor named by @p num, then
/// close it.
[[nodiscard]] std::optional<std::string> read_fd(std::string_view num)
{
  int fd = -1;
  const auto [ptr, ec] =
      std::from_chars(num.data(), num.data() + num.size(), fd);
  if (ec != std::errc {} || ptr != num.data() + num.size() || fd < 3) {
    return std::nullopt;
  }
  std::string out;
  std::array<char, 4096> buf {};
  for (;;) {
    const auto n = ::read(fd, buf.data(), buf.size());
    if (n < 0) {
      ::close(fd);
      return std::nullopt;
    }
    if (n == 0) {
      break;
    }
    out.append(buf.data(), static_cast<std::size_t>(n));
  }
  ::close(fd);
  return out;
}
#else
[[nodiscard]] std::optional<std::string> read_fd(std::string_view /*num*/)
{
  return std::nullopt;  // no fd handoff on Windows: use a 0600 key file
}
#endif

[[nodiscard]] std::string utc_now()
{
  const auto now = std::chrono::floor<std::chrono::seconds>(
      std::chrono::system_clock::now());
  return std::format("{:%FT%TZ}", now);
}

/// Arrow output stream that hashes what it forwards.
class HashingOutputStream final : public arrow::io::OutputStream
{
public:
  HashingOutputStream(std::shared_ptr<arrow::io::OutputStream> inner,
                      std::string path)
      : m_inner_(std::move(inner))
      , m_path_(std::move(path))
  {
  }

  HashingOutputStream(const HashingOutputStream&) = delete;
  HashingOutputStream& operator=(const HashingOutputStream&) = delete;
  HashingOutputStream(HashingOutputStream&&) = delete;
  HashingOutputStream& operator=(HashingOutputStream&&) = delete;

  // A destructor must not throw: finish() allocates (digest text, the
  // registry's normalised path) and an exception here is std::terminate.
  ~HashingOutputStream() override
  {
    try {
      finish();
    } catch (const std::exception& e) {
      SPDLOG_ERROR(
          "output cert: cannot record the digest of {}: {}", m_path_, e.what());
    }
  }

  arrow::Status Write(const void* data, int64_t nbytes) override
  {
    if (nbytes < 0) {
      return arrow::Status::Invalid("negative write size");
    }
    auto st = m_inner_->Write(data, nbytes);
    if (st.ok()) {
      // Hash what was actually written.
      m_sha_.update(std::span {static_cast<const std::byte*>(data),
                               static_cast<std::size_t>(nbytes)});
      m_size_ += static_cast<std::uint64_t>(nbytes);
    }
    return st;
  }

  arrow::Status Write(const std::shared_ptr<arrow::Buffer>& data) override
  {
    return Write(data->data(), data->size());
  }

  arrow::Status Flush() override { return m_inner_->Flush(); }

  arrow::Status Close() override
  {
    auto st = m_inner_->Close();
    finish();
    return st;
  }

  arrow::Result<int64_t> Tell() const override { return m_inner_->Tell(); }

  [[nodiscard]] bool closed() const override { return m_inner_->closed(); }

private:
  void finish()
  {
    if (m_done_) {
      return;
    }
    m_done_ = true;
    OutputHashRegistry::instance().record(
        m_path_, m_sha_.hex_digest(), m_size_);
  }

  std::shared_ptr<arrow::io::OutputStream> m_inner_;
  std::string m_path_;
  Sha256 m_sha_;
  std::uint64_t m_size_ {0};
  bool m_done_ {false};
};

#ifdef __linux__
struct BuildIdCtx
{
  std::string_view needle;
  std::vector<std::pair<std::string, std::string>> out;
};

int build_id_cb(dl_phdr_info* info, std::size_t /*size*/, void* data)
{
  auto* ctx = static_cast<BuildIdCtx*>(data);
  const std::string_view name =
      info->dlpi_name != nullptr ? info->dlpi_name : "";
  const bool main_exe = name.empty();
  if (ctx->needle.empty() ? !main_exe : !name.contains(ctx->needle)) {
    return 0;
  }
  // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-reinterpret-cast,performance-no-int-to-ptr)
  for (std::size_t i = 0; i < info->dlpi_phnum; ++i) {
    const auto& ph = info->dlpi_phdr[i];
    if (ph.p_type != PT_NOTE) {
      continue;
    }
    const auto* p =
        reinterpret_cast<const unsigned char*>(info->dlpi_addr + ph.p_vaddr);
    const auto* end = p + ph.p_memsz;
    while (std::cmp_less_equal(sizeof(ElfW(Nhdr)), end - p)) {
      const auto* nh = reinterpret_cast<const ElfW(Nhdr)*>(p);
      // 64-bit sizes: `n_namesz + 3` cannot wrap.
      const auto name_sz = (std::uint64_t {nh->n_namesz} + 3U) & ~3ULL;
      const auto desc_sz = (std::uint64_t {nh->n_descsz} + 3U) & ~3ULL;
      // The note (header, name, descriptor) must lie inside the segment.
      if (std::cmp_greater(sizeof(ElfW(Nhdr)) + name_sz + desc_sz, end - p)) {
        break;
      }
      const auto* desc = p + sizeof(ElfW(Nhdr)) + name_sz;
      if (nh->n_type == NT_GNU_BUILD_ID && nh->n_namesz == 4
          && std::memcmp(p + sizeof(ElfW(Nhdr)), "GNU", 4) == 0)
      {
        std::string hex;
        for (std::size_t k = 0; k < nh->n_descsz; ++k) {
          hex += std::format("{:02x}", desc[k]);
        }
        std::string path {name};
        if (main_exe) {
          std::error_code ec;
          path = fs::read_symlink("/proc/self/exe", ec).string();
        }
        ctx->out.emplace_back(std::move(path), std::move(hex));
        return 0;
      }
      p = desc + desc_sz;
    }
  }
  // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-reinterpret-cast,performance-no-int-to-ptr)
  return 0;
}
#endif

/// `solution.csv` rows (`scene,phase,status,status_name,obj_value,...`),
/// every cell as a JSON string.  The CSV is parsed by `arrow::csv`.
[[nodiscard]] std::string solution_rows_json(const fs::path& out_dir)
{
  const auto text = read_text(out_dir / "solution.csv");
  if (!text) {
    return "[]";
  }
  const auto csv = read_csv_strings(*text);
  if (!csv) {
    SPDLOG_WARN("output certificate: cannot parse solution.csv: {}",
                csv.error());
    return "[]";
  }
  std::string rows;
  for (const auto& cells : csv->rows) {
    std::string obj;
    for (std::size_t i = 0; i < csv->header.size() && i < cells.size(); ++i) {
      obj += std::format(
          "{}{}: {}", obj.empty() ? "" : ", ", q(csv->header[i]), q(cells[i]));
    }
    rows += std::format("{}{{{}}}", rows.empty() ? "" : ", ", obj);
  }
  return "[" + rows + "]";
}

/// Top-level scalar members of `solver_status.json` worth certifying.
/// The file is parsed as JSON and every value re-emitted (strings escaped,
/// numbers canonical), never spliced verbatim into the signed text.
[[nodiscard]] std::string solver_status_members(const fs::path& out_dir)
{
  auto text = read_text(out_dir / "solver_status.json");
  if (!text) {
    return {};
  }
  constexpr std::array<std::string_view, 7> keys {
      "status",
      "method",
      "solver",
      "lower_bound",
      "upper_bound",
      "gap",
      "iterations",
  };
  std::array<std::optional<std::string>, keys.size()> values;
  try {
    const auto view = json_document(*text);
    const daw::json::json_value root {
        daw::string_view {view.data(), view.size()}};
    if (!root.is_class()) {
      return {};
    }
    for (const auto& jp : root) {
      if (!jp.name) {
        continue;
      }
      const auto* const it = std::ranges::find(
          keys, std::string_view {jp.name->data(), jp.name->size()});
      if (it == keys.end()) {
        continue;
      }
      auto& slot = values[static_cast<std::size_t>(it - keys.begin())];
      const auto& v = jp.value;
      if (slot) {
        continue;  // first occurrence wins
      }
      if (v.is_string()) {
        slot = q(v.as<std::string>());
      } else if (v.is_number()) {
        if (const auto d = v.as<double>(); std::isfinite(d)) {
          slot = gtopt::attestation::es_number(d);
        }
      } else if (v.is_bool()) {
        slot = v.as<bool>() ? "true" : "false";
      } else if (v.is_null()) {
        slot = "null";
      }
    }
  } catch (const daw::json::json_exception& e) {
    SPDLOG_WARN("output cert: solver_status.json is not valid JSON ({})",
                e.reason());
    return {};
  } catch (const std::exception& e) {
    SPDLOG_WARN("output cert: cannot read solver_status.json: {}", e.what());
    return {};
  }
  std::string out;
  for (const auto& [key, value] : std::views::zip(keys, values)) {
    if (value) {
      out += std::format("{}{}: {}", out.empty() ? "" : ", ", q(key), *value);
    }
  }
  return out;
}

}  // namespace

bool resolve_output_cert(const IntegrityOptions& integrity)
{
  if (integrity.output_cert) {
    return *integrity.output_cert == "on";
  }
  return integrity.effective_manifest()
      || integrity.input_verify.value_or("") == "strict";
}

OutputHashRegistry& OutputHashRegistry::instance()
{
  static OutputHashRegistry reg;
  return reg;
}

void OutputHashRegistry::reset(bool active)
{
  const std::scoped_lock lock(m_mutex_);
  m_active_ = active;
  m_entries_.clear();
}

bool OutputHashRegistry::active() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_active_;
}

void OutputHashRegistry::record(const fs::path& path,
                                std::string sha256,
                                std::uint64_t size)
{
  const std::scoped_lock lock(m_mutex_);
  if (!m_active_) {
    return;
  }
  m_entries_[absolute_normal(path)] = Entry {
      .sha256 = std::move(sha256),
      .size = size,
  };
}

std::map<std::string, OutputHashRegistry::Entry> OutputHashRegistry::entries()
    const
{
  const std::scoped_lock lock(m_mutex_);
  return m_entries_;
}

std::shared_ptr<arrow::io::OutputStream> hashing_stream(
    std::shared_ptr<arrow::io::OutputStream> inner, const fs::path& path)
{
  if (!OutputHashRegistry::instance().active()) {
    return inner;
  }
  return std::make_shared<HashingOutputStream>(std::move(inner), path.string());
}

std::vector<std::pair<std::string, std::string>> loaded_build_ids(
    std::string_view needle)
{
#ifdef __linux__
  BuildIdCtx ctx {.needle = needle, .out = {}};
  ::dl_iterate_phdr(build_id_cb, &ctx);
  return ctx.out;
#else
  (void)needle;  // no GNU build-ids outside ELF/Linux
  return {};
#endif
}

namespace
{

/// Path of @p abs relative to @p root ('/'-separated), or the file name
/// when it lies on another root.
[[nodiscard]] std::string rel_to(const fs::path& abs, const fs::path& root)
{
  if (root.empty()) {
    return abs.filename().generic_string();
  }
  const auto rel = fs::path(abs).lexically_normal().lexically_relative(
      fs::path(root).lexically_normal());
  return rel.empty() ? abs.filename().generic_string() : rel.generic_string();
}

/// The base64 line of a minisign public key text.
[[nodiscard]] std::string pub_b64(std::string_view text)
{
  const auto nl = text.find('\n');
  auto line = nl == std::string_view::npos ? text : text.substr(nl + 1);
  if (const auto e = line.find('\n'); e != std::string_view::npos) {
    line = line.substr(0, e);
  }
  return std::string {line};
}

[[nodiscard]] std::string file_sha_or_empty(const fs::path& p)
{
  return sha256_file_hex(p).value_or("");
}

/// Executable path of this process (empty when unknown).
[[nodiscard]] fs::path self_exe()
{
#ifdef __linux__
  std::error_code ec;
  return fs::read_symlink("/proc/self/exe", ec);
#else
  return {};
#endif
}

}  // namespace

std::expected<fs::path, std::string> write_certificate(
    const fs::path& out_dir,
    const RunInfo& run,
    bool full,
    const std::string& sign_key)
{
  namespace at = gtopt::attestation;
  const auto& manifest = RunManifest::instance();
  const auto& guard = case_cred::CaseCredentialGuard::instance();
  std::error_code ec;

  // ── signing key first: a bad key fails before anything is written ──
  std::string key_path = sign_key;
  if (key_path.empty()) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe)
    if (const char* env = std::getenv(std::string {sign_key_env}.c_str());
        env != nullptr)
    {
      key_path = env;
    }
  }
  std::optional<MinisignSecretKey> key;
  if (!key_path.empty()) {
    // `fd:N`: the key arrives on an inherited descriptor (run_gtopt's
    // ephemeral run key), never on argv or in the environment.  The
    // portable fallback is a private 0600 file the caller deletes.
    auto text = key_path.starts_with("fd:") ? read_fd(key_path.substr(3))
                                            : read_text(key_path);
    if (!text) {
      return std::unexpected(std::format(
          "output_sign_key {}: cannot read it (a minisign secret key file, "
          "or fd:N from run_gtopt)",
          key_path));
    }
    auto k = parse_minisign_secret_key(*text);
    std::ranges::fill(*text, '\0');
    if (!k) {
      return std::unexpected(std::format(
          "output_sign_key {}: {} (create one with `gtopt-case keygen`)",
          key_path,
          k.error()));
    }
    key = *k;  // trivially copyable: copy, then wipe the source
    k->wipe();
  }

  // ── inputs: what the manifest / credential already hashed ──────────
  fs::path case_root;
  for (const auto& e : manifest.entries()) {
    if (e.role == manifest_role::planning_json) {
      case_root = fs::path(e.abs_path).parent_path();
      break;
    }
  }
  if (case_root.empty()) {
    for (const auto& r : guard.reports()) {
      case_root = fs::path(absolute_normal(r.path)).parent_path();
      break;
    }
  }
  std::string input_files;
  if (manifest.enabled()) {
    for (const auto& e : manifest.entries()) {
      if (e.process_scope) {
        continue;
      }
      input_files += std::format(
          "{}\n        {{\"role\": {}, \"path\": {}, \"sha256\": {}}}",
          input_files.empty() ? "" : ",",
          q(e.role),
          q(rel_to(e.abs_path, case_root)),
          q(e.sha256));
    }
  }
  std::string creds;
  for (const auto& r : guard.reports()) {
    const auto& c = r.credential;
    creds += std::format(
        "{}\n        {{\"case_credential_id\": {}, \"path\": {}, "
        "\"signature\": {}, \"key_id\": {}, \"trusted\": {}, "
        "\"tool\": {}, \"version\": {}, \"author\": {}, \"created_at\": {}, "
        "\"source\": {}, \"source_hash\": {}, \"inputs_digest\": {}, "
        "\"files\": [",
        creds.empty() ? "" : ",",
        q(r.credential_id),
        q(rel_to(absolute_normal(r.path), case_root)),
        q(r.signature_state()),
        q(r.key_id),
        r.trusted() ? "true" : "false",
        q(c ? c->tool : ""),
        q(c ? c->version : ""),
        q(c ? c->author : ""),
        q(c ? c->created_at : ""),
        q(c ? c->source_description : ""),
        q(c ? c->source_hash : ""),
        q(c ? c->inputs_digest : ""));
    if (c) {
      for (bool first = true; const auto& f : c->inputs) {
        creds += std::format(R"({}{{"role": {}, "path": {}, "sha256": {}}})",
                             first ? "" : ", ",
                             q(f.role),
                             q(f.path),
                             q(f.sha256));
        first = false;
      }
    }
    creds += "]}";
  }
  const auto inputs = std::format(
      "    \"inputs\": {{\n      \"case_credential_id\": {},\n"
      "      \"credential_mode\": {},\n      \"case_credentials\": [{}{}],\n"
      "      \"manifest_inputs_digest\": {},\n      \"files\": [{}{}]\n"
      "    }},\n",
      q(guard.credential_id()),
      q(guard.active() ? cuts::cut_verify_mode_name(guard.mode()) : "off"),
      creds,
      creds.empty() ? "" : "\n      ",
      q(manifest.enabled() ? manifest.inputs_digest() : std::string {}),
      input_files,
      input_files.empty() ? "" : "\n      ");

  // ── code ────────────────────────────────────────────────────────────
  const auto build = build_info();
  std::string exe_id;
  if (const auto ids = loaded_build_ids(""); !ids.empty()) {
    // ids is non-empty here (the if-guard); cppcheck misses it.
    // cppcheck-suppress containerOutOfBounds
    exe_id = ids.front().second;
  }
  // SHA-256 of the binary and the plugins: the link to an install
  // manifest.  A full read of each file, so `full` tier only.
  const auto exe = self_exe();
  std::string plugins;
  for (const auto& [path, id] : loaded_build_ids("gtopt_solver_")) {
    plugins += std::format(R"({}{{"name": {}, "build_id": {}, "sha256": {}}})",
                           plugins.empty() ? "" : ", ",
                           q(fs::path(path).filename().string()),
                           q(id),
                           q(full ? file_sha_or_empty(path) : std::string {}));
  }
  const auto code = std::format(
      "    \"code\": {{\"gtopt_version\": {}, \"git_revision\": {}, "
      "\"build_tag\": {}, \"binary\": {{\"name\": {}, \"build_id\": {}, "
      "\"sha256\": {}}}, \"plugins\": [{}], "
      "\"solver\": {{\"name\": {}, \"version\": {}}}}},\n",
      q(build.version),
      q(build.git_revision),
      q(build.build_tag),
      q(exe.filename().string()),
      q(exe_id),
      q(full && !exe.empty() ? file_sha_or_empty(exe) : std::string {}),
      plugins,
      q(run.solver_name),
      q(run.solver_version));

  // ── run ─────────────────────────────────────────────────────────────
  std::string fps;
  for (const auto& [key2, val] : run.fingerprints) {
    fps += std::format(
        "{}{{\"scene_uid\": {}, \"phase_uid\": {}, \"structural\": {}, "
        "\"values_exact\": {}}}",
        fps.empty() ? "" : ", ",
        key2.first,
        key2.second,
        q(val.first),
        q(val.second));
  }
  std::string options = "null";
  std::string options_sha;
  if (!run.options_json.empty()) {
    if (auto canon = at::jcs_canonicalize(run.options_json); canon) {
      options = *canon;
      options_sha = sha256_hex(*canon);
    }
  }
  const auto run_json = std::format(
      "    \"run\": {{\"manifest_id\": {}, \"status\": {}, \"method\": {}, "
      "\"solver_status\": {{{}}}, \"solution\": {}, "
      "\"lp_fingerprints\": [{}],\n      \"options_sha256\": {},\n"
      "      \"options\": {}}},\n",
      q(manifest.enabled() ? manifest.manifest_id() : std::string {}),
      q(run.status),
      q(run.method),
      solver_status_members(out_dir),
      solution_rows_json(out_dir),
      fps,
      q(options_sha),
      options);

  // ── outputs ─────────────────────────────────────────────────────────
  const auto streamed = OutputHashRegistry::instance().entries();
  std::vector<std::tuple<std::string, std::uint64_t, std::string, std::string>>
      files;  // rel, size, sha, how
  std::vector<std::string> skipped;
  std::vector<std::string> unsafe;
  const auto cert_name = std::string {file_name};
  const auto sums_name = std::string {at::sums_file_name};
  // The run's own logs keep growing after the certificate (this very
  // write is logged): list them as skipped, never hash them.
  const auto log_dir = run.log_directory.empty()
      ? std::string {}
      : absolute_normal(run.log_directory);
  const auto live_log = [&](const std::string& abs, const std::string& name)
  {
    if (log_dir.empty() || !name.ends_with(".log")) {
      return false;
    }
    const auto parent = fs::path(abs).parent_path().string();
    return parent == log_dir || parent.starts_with(log_dir + "/");
  };
  if (fs::is_directory(out_dir, ec)) {
    // Explicit increment(ec): a range-for's operator++ throws
    // filesystem_error (a subdirectory removed mid-walk, ...) out of this
    // error-returning function.  Unreadable subdirectories are skipped.
    std::error_code walk_ec;
    fs::recursive_directory_iterator it {
        out_dir, fs::directory_options::skip_permission_denied, walk_ec};
    for (; !walk_ec && it != fs::recursive_directory_iterator {};
         it.increment(walk_ec))
    {
      const auto& e = *it;
      // A symlink is not run output: never hash what it points at.
      if (!fs::is_regular_file(e.symlink_status(ec))) {
        continue;
      }
      const auto name = e.path().filename().string();
      if (name == cert_name || name == cert_name + ".minisig"
          || name == sums_name || name == sums_name + ".minisig"
          || name.ends_with(".tmp"))
      {
        continue;
      }
      const auto abs = absolute_normal(e.path());
      const auto rel = e.path().lexically_relative(out_dir).generic_string();
      if (!at::sums_safe_path(rel)) {
        unsafe.push_back(rel);
        continue;
      }
      if (live_log(abs, name)) {
        skipped.push_back(rel);
        continue;
      }
      const auto size = e.file_size(ec);
      if (const auto it = streamed.find(abs);
          it != streamed.end() && it->second.size == size)
      {
        files.emplace_back(rel, size, it->second.sha256, "streamed");
        continue;
      }
      const bool small = size <= small_file_bytes
          && (name.ends_with(".json") || name.ends_with(".csv"));
      if (full || small) {
        files.emplace_back(rel,
                           size,
                           file_sha_or_empty(e.path()),
                           small && !full ? "small" : "post");
      } else {
        skipped.push_back(rel);
      }
    }
    if (walk_ec) {
      return std::unexpected(std::format("cannot list output directory {}: {}",
                                         out_dir.string(),
                                         walk_ec.message()));
    }
  }
  std::ranges::sort(files);
  std::ranges::sort(skipped);
  std::vector<std::pair<std::string, std::string>> sums_rows;
  std::string subject;
  std::string out_files;
  for (const auto& [rel, size, sha, how] : files) {
    if (sha.empty()) {
      skipped.push_back(rel);
      continue;
    }
    sums_rows.emplace_back(rel, sha);
    subject +=
        std::format("{}\n    {{\"name\": {}, \"digest\": {{\"sha256\": {}}}}}",
                    subject.empty() ? "" : ",",
                    q(rel),
                    q(sha));
    out_files += std::format(
        "{}\n        {{\"path\": {}, \"size\": {}, "
        "\"hash\": {}}}",
        out_files.empty() ? "" : ",",
        q(rel),
        size,
        q(how));
  }
  const auto sums = at::sha256sums_text(std::move(sums_rows));
  const auto outputs_digest = sha256_hex(sums);
  std::string skipped_json;
  for (const auto& s : skipped) {
    skipped_json += (skipped_json.empty() ? "" : ", ") + q(s);
  }
  std::string unsafe_json;
  for (const auto& s : unsafe) {
    unsafe_json += (unsafe_json.empty() ? "" : ", ") + q(s);
  }
  const auto outputs = std::format(
      "    \"outputs\": {{\n      \"tier\": {},\n"
      "      \"sums_file\": {},\n      \"outputs_digest\": {},\n"
      "      \"skipped\": [{}],\n      \"unlisted_unsafe_names\": [{}],\n"
      "      \"files\": [{}{}]\n    }}\n",
      q(full ? "full" : "light"),
      q(sums_name),
      q(outputs_digest),
      skipped_json,
      unsafe_json,
      out_files,
      out_files.empty() ? "" : "\n      ");

  std::string signer;
  if (key) {
    signer = std::format(
        "    \"signer\": {{\"signed\": true, \"key_id\": {}, "
        "\"public_key\": {}, \"note\": {}}},\n",
        q(key->key_id_hex()),
        q(pub_b64(key->public_key_text())),
        q("minisign Ed25519 (prehashed) over the exact bytes of this file; "
          "trusted only when the key id is in the verifier's trust dir"));
  } else {
    signer = std::format(
        "    \"signer\": {{\"signed\": false, \"key_id\": \"\", "
        "\"public_key\": \"\", \"note\": {}}},\n",
        q("unsigned: no output_sign_key configured -- the hashes prove "
          "consistency only; sign with output_sign_key or run_gtopt "
          "--sign-run"));
  }

  std::string doc = "{\n";
  doc += std::format("  \"_type\": {},\n", q(at::statement_type));
  doc += std::format(
      "  \"subject\": [{}{}],\n", subject, subject.empty() ? "" : "\n  ");
  doc += std::format("  \"predicateType\": {},\n", q(at::run_predicate_type));
  doc += "  \"predicate\": {\n";
  doc += std::format("    \"format\": {},\n", q(cert_format));
  doc += std::format("    \"format_version\": {},\n", cert_format_version);
  doc += std::format("    \"created_at\": {},\n", q(utc_now()));
  doc += signer;
  doc += inputs;
  doc += code;
  doc += run_json;
  doc += outputs;
  doc += "  }\n}\n";

  const auto path = out_dir / file_name;
  const auto sums_path = out_dir / sums_name;
  if (auto w = at::write_file_atomic(sums_path, sums); !w) {
    return std::unexpected(w.error());
  }
  if (auto w = at::write_file_atomic(path, doc); !w) {
    return std::unexpected(w.error());
  }
  const auto sig_path = fs::path(path.string() + ".minisig");
  const auto sums_sig_path = fs::path(sums_path.string() + ".minisig");
  if (key) {
    const auto stamp = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    auto sig = sign_minisign(
        doc,
        *key,
        std::format("timestamp:{}\tfile:{}\thashed", stamp, file_name));
    auto sums_sig = sign_minisign(
        sums,
        *key,
        std::format("timestamp:{}\tfile:{}\thashed", stamp, sums_name));
    key->wipe();
    if (!sig) {
      return std::unexpected(sig.error());
    }
    if (!sums_sig) {
      return std::unexpected(sums_sig.error());
    }
    if (auto w = at::write_file_atomic(sig_path, *sig); !w) {
      return std::unexpected(w.error());
    }
    if (auto w = at::write_file_atomic(sums_sig_path, *sums_sig); !w) {
      return std::unexpected(w.error());
    }
  } else {
    fs::remove(sig_path, ec);
    fs::remove(sums_sig_path, ec);
  }
  return out_dir / file_name;  // fresh value: moved, not copied
}

}  // namespace gtopt::output_cert
