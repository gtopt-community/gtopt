/**
 * @file      sealed_loader.cpp
 * @brief     Verified dlopen for a sealed gtopt (see sealed_loader.hpp)
 * @date      2026-12-02
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/closed_runtime.hpp>
#include <gtopt/install_manifest.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/platform/posix_io.hpp>
#include <gtopt/plugin_integrity.hpp>
#include <gtopt/sealed_loader.hpp>
#include <gtopt/sha256.hpp>

#if GTOPT_PLATFORM_POSIX
#  include <dlfcn.h>
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace gtopt::sealed
{

namespace fs = std::filesystem;

namespace
{

#if GTOPT_PLATFORM_WINDOWS
/// Sealed mode is milestone M6 of the Windows port: every verified load
/// is refused, never done without the checks.
constexpr std::string_view k_sealed_windows =
    "sealed mode (verified plugin loading) is not available on Windows yet "
    "(docs/design/windows-port.md, milestone M6)";
#endif

#if GTOPT_PLATFORM_POSIX
constexpr std::size_t k_hash_chunk = std::size_t {1} << 20U;
/// Bound on manifest-listed dependency chains (a cycle is cut anyway).
constexpr int k_max_dependency_depth = 8;
#endif

#if GTOPT_PLATFORM_POSIX
[[nodiscard]] std::string errno_text()
{
  return std::strerror(errno);  // NOLINT(concurrency-mt-unsafe)
}
#endif

[[nodiscard]] fs::path absolute_normal(const fs::path& p)
{
  std::error_code ec;
  const auto abs = fs::absolute(p, ec);
  return (ec ? p : abs).lexically_normal();
}

#if GTOPT_PLATFORM_POSIX
/// Ownership / mode rule shared by lstat (path walk) and fstat (open fd).
[[nodiscard]] std::string mode_problem(const fs::path& p,
                                       const struct stat& st,
                                       std::string_view what,
                                       unsigned euid)
{
  if (st.st_uid != 0 && st.st_uid != euid) {
    return std::format(
        "{} {} is owned by uid {}, not by root or the user gtopt runs as "
        "(uid {})",
        what,
        p.string(),
        st.st_uid,
        euid);
  }
  if ((st.st_mode & (mode_t {S_IWGRP} | mode_t {S_IWOTH})) != 0) {
    return std::format("{} {} is writable by {}",
                       what,
                       p.string(),
                       (st.st_mode & S_IWOTH) != 0 ? "others" : "its group");
  }
  return {};
}
#endif

std::mutex& trusted_mutex()
{
  static std::mutex m;
  return m;
}

std::optional<std::expected<TrustedFiles, std::string>>& testing_trusted()
{
  static std::optional<std::expected<TrustedFiles, std::string>> value;
  return value;
}

[[nodiscard]] std::expected<void*, std::string> dlopen_verified_impl(
    const fs::path& path,
    const TrustedFiles& trusted,
    int flags,
    int depth,
    std::map<fs::path, void*>& loaded);

#if GTOPT_PLATFORM_POSIX
/// Verify and load the manifest-listed `DT_NEEDED` libraries of @p file.
[[nodiscard]] std::expected<void, std::string> load_dependencies(
    const VerifiedFile& file,
    const TrustedFiles& trusted,
    int depth,
    std::map<fs::path, void*>& loaded)
{
  auto elf = read_elf_identity(file.proc_path());
  if (!elf) {
    return std::unexpected(
        std::format("{}: {}", file.path().string(), elf.error()));
  }
  for (const auto& needed : elf->needed) {
    if (const auto dep = trusted.find_by_name(needed); !dep.empty()) {
      // Satisfies the plugin's DT_NEEDED by soname before it is loaded:
      // the dynamic loader matches an already loaded object, whatever
      // the plugin's RUNPATH says.
      auto h = dlopen_verified_impl(
          dep, trusted, RTLD_NOW | RTLD_GLOBAL, depth + 1, loaded);
      if (!h) {
        return std::unexpected(std::format("dependency {} of {}: {}",
                                           needed,
                                           file.path().string(),
                                           h.error()));
      }
      continue;
    }
    // Not listed: it must not come from inside the install (where the
    // site installer would have listed it).
    const auto in_runpath =
        resolve_in_runpath(needed, elf->runpath, file.path().parent_path());
    if (!in_runpath.empty()
        && trusted.inside_prefix(absolute_normal(in_runpath)))
    {
      return std::unexpected(std::format(
          "dependency {} of {} is inside the install ({}) but not listed in "
          "the install manifest",
          needed,
          file.path().string(),
          in_runpath.string()));
    }
    SPDLOG_DEBUG(
        "sealed: {} needs {} (not in the manifest: resolved by the "
        "dynamic loader)",
        file.path().string(),
        needed);
  }
  // Run-time dlopen()s by name through $ORIGIN (HiPO's libhighs_extras):
  // $ORIGIN of a library mapped from /proc/<pid>/fd no longer names its
  // directory, so the listed companion is verified and loaded here.
  for (const auto companion :
       dlopen_companions(file.path().filename().string()))
  {
    const auto dep = trusted.find_by_name(companion);
    if (dep.empty()) {
      // Installed next to the library but not listed: the library's own
      // dlopen would map it unverified (#1214).  Refused, like
      // an unlisted DT_NEEDED inside the install.
      std::error_code ec;
      const auto beside = file.path().parent_path() / companion;
      if (fs::exists(beside, ec)) {
        return std::unexpected(std::format(
            "companion {} of {} is installed ({}) but not listed in the "
            "install manifest",
            companion,
            file.path().string(),
            beside.string()));
      }
      // Not installed (a HiGHS built without HiPO): nothing to verify.
      // With the loader variables refused in an installed sealed gtopt
      // (strict_loader_implied) the library's dlopen finds nothing else.
      SPDLOG_DEBUG("sealed: {} may load {} (not installed, not listed)",
                   file.path().string(),
                   companion);
      continue;
    }
    auto h = dlopen_verified_impl(
        dep, trusted, RTLD_NOW | RTLD_GLOBAL, depth + 1, loaded);
    if (!h) {
      return std::unexpected(std::format("companion {} of {}: {}",
                                         companion,
                                         file.path().string(),
                                         h.error()));
    }
  }
  return {};
}

std::expected<void*, std::string> dlopen_verified_impl(
    const fs::path& path,
    const TrustedFiles& trusted,
    int flags,
    int depth,
    std::map<fs::path, void*>& loaded)
{
  if (depth > k_max_dependency_depth) {
    return std::unexpected(
        std::format("{}: dependency chain too deep", path.string()));
  }
  const auto abs = absolute_normal(path);
  if (const auto it = loaded.find(abs); it != loaded.end()) {
    if (it->second == nullptr) {
      return std::unexpected(std::format("{}: dependency cycle", abs.string()));
    }
    return it->second;  // a shared dependency, verified once
  }
  loaded.emplace(abs, nullptr);
  auto file = open_verified(abs, trusted, ::geteuid());
  if (!file) {
    return std::unexpected(file.error());
  }
  if (auto deps = load_dependencies(*file, trusted, depth, loaded); !deps) {
    return std::unexpected(deps.error());
  }
  auto handle = dlopen_fd(*file, flags);
  if (handle) {
    loaded[abs] = *handle;
  }
  return handle;
}
#else
std::expected<void*, std::string> dlopen_verified_impl(
    const fs::path& path,
    [[maybe_unused]] const TrustedFiles& trusted,
    [[maybe_unused]] int flags,
    [[maybe_unused]] int depth,
    [[maybe_unused]] std::map<fs::path, void*>& loaded)
{
  return std::unexpected(
      std::format("{}: {}", path.string(), k_sealed_windows));
}
#endif

}  // namespace

std::vector<std::string_view> dlopen_companions(std::string_view file_name)
{
  if (file_name.starts_with("libhighs.so")) {
    return {"libhighs_extras.so"};
  }
  return {};
}

// ── TrustedFiles ───────────────────────────────────────────────────────────

const std::string* TrustedFiles::digest_of(const fs::path& abs_path) const
{
  const auto it = sha256.find(abs_path.lexically_normal());
  return it == sha256.end() ? nullptr : &it->second;
}

fs::path TrustedFiles::find_by_name(std::string_view name) const
{
  const auto it = std::ranges::find_if(
      sha256, [name](const auto& kv) { return kv.first.filename() == name; });
  return it == sha256.end() ? fs::path {} : it->first;
}

bool TrustedFiles::inside_prefix(const fs::path& abs_path) const
{
  const auto rel = abs_path.lexically_normal().lexically_relative(prefix);
  return !rel.empty() && *rel.begin() != "..";
}

bool require_signature_for(const char* env_value)
{
  if (env_value == nullptr || *env_value == '\0') {
    return true;
  }
  if (const auto flag = parse_env_flag(env_value); flag.has_value()) {
    return *flag;
  }
  SPDLOG_WARN(
      "sealed: ignoring {}='{}' (expected 0/false/no/off to opt out); a "
      "verified install manifest signature stays required",
      require_signature_env,
      env_value);
  return true;
}

std::expected<TrustedFiles, std::string> load_trusted_files(
    const fs::path& manifest_path,
    const fs::path& trust_dir,
    bool require_signature)
{
  auto signed_manifest =
      install_manifest::load_signed(manifest_path, trust_dir);
  if (!signed_manifest) {
    return std::unexpected(signed_manifest.error());
  }
  const auto& signature = signed_manifest->signature;
  if (!signature.starts_with("verified")) {
    const auto missing = signature == "unsigned"
        ? std::format("no {}.minisig signature next to it",
                      manifest_path.filename().string())
        : std::format("its signer ({}) has no key in {}",
                      signature,
                      trust_dir.string());
    if (require_signature) {
      return std::unexpected(std::format(
          "{}: install manifest signature {}: a sealed install requires one "
          "verified by a key of {} ({}); sign the manifest and install the "
          "release key there, or set {}=0 to accept an unsigned or untrusted "
          "manifest with a warning",
          manifest_path.string(),
          signature,
          trust_dir.string(),
          missing,
          require_signature_env));
    }
    SPDLOG_WARN(
        "sealed: install manifest {} signature {} ({}); accepted because "
        "{}=0 opts out of the required signature",
        manifest_path.string(),
        signature,
        missing,
        require_signature_env);
  }
  TrustedFiles out {
      .manifest = manifest_path,
      .prefix = absolute_normal(signed_manifest->prefix),
      .signature = signature,
      .sha256 = {},
  };
  for (const auto& s : signed_manifest->manifest.subjects) {
    out.sha256.emplace((out.prefix / s.name).lexically_normal(), s.sha256);
  }
  return out;
}

const std::expected<TrustedFiles, std::string>& running_trusted_files()
{
  const std::scoped_lock lock(trusted_mutex());
  if (const auto& t = testing_trusted(); t.has_value()) {
    return *t;
  }
  static const auto files = [] -> std::expected<TrustedFiles, std::string>
  {
    const auto manifest = install_manifest::running_manifest_path();
    std::error_code ec;
    if (manifest.empty() || !fs::is_regular_file(manifest, ec)) {
      return std::unexpected(std::format(
          "no install manifest{} (a sealed gtopt loads plugins only from a "
          "signed install)",
          manifest.empty() ? std::string {} : " " + manifest.string()));
    }
    // NOLINTNEXTLINE(concurrency-mt-unsafe)
    const char* require =
        std::getenv(std::string {require_signature_env}.c_str());
    // Returned BY VALUE: the lambda's return type is the expected itself,
    // not the reference running_trusted_files() returns (cppcheck mixes the
    // two up).
    // cppcheck-suppress [returnReference, returnTempReference]
    return load_trusted_files(manifest,
                              install_manifest::release_trust_dir(),
                              require_signature_for(require));
  }();
  return files;
}

void set_trusted_files_for_testing(std::optional<TrustedFiles> files)
{
  const std::scoped_lock lock(trusted_mutex());
  if (files) {
    testing_trusted() = std::move(*files);
  } else {
    testing_trusted().reset();
  }
}

// ── path checks ────────────────────────────────────────────────────────────

std::string path_security_problem(const fs::path& abs_path, unsigned euid)
{
  const auto p = abs_path.lexically_normal();
  if (!p.is_absolute()) {
    return std::format("{} is not an absolute path", p.string());
  }
#if GTOPT_PLATFORM_WINDOWS
  // Owner / ACL checks are M6: refuse instead of passing unchecked.
  std::ignore = euid;
  return std::format("{}: {}", p.string(), k_sealed_windows);
#else
  struct stat st {};
  if (::lstat(p.c_str(), &st) != 0) {
    return std::format("cannot stat {}: {}", p.string(), errno_text());
  }
  if (S_ISLNK(st.st_mode)) {
    return std::format("{} is a symbolic link", p.string());
  }
  if (!S_ISREG(st.st_mode)) {
    return std::format("{} is not a regular file", p.string());
  }
  if (auto why = mode_problem(p, st, "file", euid); !why.empty()) {
    return why;
  }
  for (auto dir = p.parent_path(); !dir.empty(); dir = dir.parent_path()) {
    if (::lstat(dir.c_str(), &st) != 0) {
      return std::format("cannot stat {}: {}", dir.string(), errno_text());
    }
    if (S_ISLNK(st.st_mode)) {
      return std::format("directory {} is a symbolic link", dir.string());
    }
    if (!S_ISDIR(st.st_mode)) {
      return std::format("{} is not a directory", dir.string());
    }
    // A root-owned sticky directory (/tmp) is accepted although others
    // may write it: the sticky bit lets only an entry's owner or root
    // rename or remove it, and the entry below it was checked to be
    // owned by root or euid.
    const bool root_sticky = st.st_uid == 0 && (st.st_mode & S_ISVTX) != 0;
    if (auto why = mode_problem(dir, st, "directory", euid);
        !why.empty() && !root_sticky)
    {
      return why;
    }
    if (dir == dir.root_path()) {
      break;
    }
  }
  return {};
#endif
}

// ── VerifiedFile ───────────────────────────────────────────────────────────

VerifiedFile::VerifiedFile(int fd, fs::path path, std::string sha256)
    : m_fd_(fd)
    , m_path_(std::move(path))
    , m_sha_(std::move(sha256))
{
}

VerifiedFile::VerifiedFile(VerifiedFile&& other) noexcept
    : m_fd_(std::exchange(other.m_fd_, -1))
    , m_path_(std::move(other.m_path_))
    , m_sha_(std::move(other.m_sha_))
{
}

VerifiedFile& VerifiedFile::operator=(VerifiedFile&& other) noexcept
{
  if (this != &other) {
    if (m_fd_ >= 0) {
      platform::close_fd(m_fd_);
    }
    m_fd_ = std::exchange(other.m_fd_, -1);
    m_path_ = std::move(other.m_path_);
    m_sha_ = std::move(other.m_sha_);
  }
  return *this;
}

VerifiedFile::~VerifiedFile()
{
  if (m_fd_ >= 0) {
    platform::close_fd(m_fd_);
  }
}

std::string VerifiedFile::proc_path() const
{
  return platform::proc_fd_path(m_fd_);
}

std::string listing_problem(const fs::path& path,
                            const TrustedFiles& trusted,
                            unsigned euid)
{
  const auto abs = absolute_normal(path);
  if (auto why = path_security_problem(abs, euid); !why.empty()) {
    return why;
  }
  if (trusted.digest_of(abs) == nullptr) {
    return std::format("{} is not listed in the install manifest {}",
                       abs.string(),
                       trusted.manifest.string());
  }
  return {};
}

std::string running_listing_problem(const fs::path& path)
{
  const auto& trusted = running_trusted_files();
  if (!trusted) {
    return trusted.error();
  }
#if GTOPT_PLATFORM_POSIX
  return listing_problem(path, *trusted, ::geteuid());
#else
  return listing_problem(path, *trusted, 0);
#endif
}

std::expected<VerifiedFile, std::string> open_verified(
    const fs::path& path, const TrustedFiles& trusted, unsigned euid)
{
  const auto abs = absolute_normal(path);
  if (const auto why = listing_problem(abs, trusted, euid); !why.empty()) {
    return std::unexpected(why);
  }
#if GTOPT_PLATFORM_WINDOWS
  // Unreachable (listing_problem refuses on Windows); kept explicit.
  return std::unexpected(std::format("{}: {}", abs.string(), k_sealed_windows));
#else
  const auto* want = trusted.digest_of(abs);
  struct stat before {};
  if (::lstat(abs.c_str(), &before) != 0) {
    return std::unexpected(
        std::format("cannot stat {}: {}", abs.string(), errno_text()));
  }
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,hicpp-vararg)
  const int fd = ::open(abs.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    return std::unexpected(
        std::format("cannot open {}: {}", abs.string(), errno_text()));
  }
  VerifiedFile file {fd, abs, {}};
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    return std::unexpected(std::format("{}: not a regular file", abs.string()));
  }
  if (st.st_dev != before.st_dev || st.st_ino != before.st_ino) {
    return std::unexpected(std::format(
        "{} was replaced while it was being checked", abs.string()));
  }
  if (const auto why = mode_problem(abs, st, "file", euid); !why.empty()) {
    return std::unexpected(why);
  }
  Sha256 h;
  std::vector<std::byte> buf(k_hash_chunk);
  off_t off = 0;
  while (true) {
    const auto n = ::pread(fd, buf.data(), buf.size(), off);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return std::unexpected(
          std::format("read {}: {}", abs.string(), errno_text()));
    }
    if (n == 0) {
      break;
    }
    h.update(std::span {buf}.first(static_cast<std::size_t>(n)));
    off += n;
  }
  auto got = h.hex_digest();
  if (got != *want) {
    return std::unexpected(
        std::format("{}: SHA-256 {} differs from the install manifest's {}",
                    abs.string(),
                    got.substr(0, 16),
                    want->substr(0, 16)));
  }
  return VerifiedFile {file.release(), abs, std::move(got)};
#endif
}

std::expected<void*, std::string> dlopen_fd(VerifiedFile& file, int flags)
{
#if GTOPT_PLATFORM_WINDOWS
  std::ignore = flags;
  return std::unexpected(
      std::format("{}: {}", file.path().string(), k_sealed_windows));
#else
  const auto proc = file.proc_path();
  void* handle = ::dlopen(proc.c_str(), flags);
  if (handle == nullptr) {
    const char* err = ::dlerror();
    return std::unexpected(std::format("dlopen {} (verified {}): {}",
                                       proc,
                                       file.path().string(),
                                       err != nullptr ? err : "unknown"));
  }
  // Same contract as the standard loader's race-free open
  // (plugin_loader.cpp): the mapping's link-map name is
  // "/proc/<pid>/fd/<n>", which the identity checks resolve through the
  // descriptor — the descriptor must stay open for the process
  // lifetime (deliberately leaked, like plugin handles).
  platform::keep_fd_open(file.release());
  return handle;
#endif
}

std::expected<void*, std::string> dlopen_verified(const fs::path& path,
                                                  const TrustedFiles& trusted,
                                                  int flags)
{
  std::map<fs::path, void*> loaded;
  return dlopen_verified_impl(path, trusted, flags, 0, loaded);
}

std::vector<fs::path> plugin_search_dirs(std::string_view env_dir,
                                         const fs::path& exe_dir,
                                         const TrustedFiles* trusted)
{
  std::vector<fs::path> dirs;
  if (!env_dir.empty()) {
    std::error_code ec;
    const auto dir = fs::weakly_canonical(fs::path {env_dir}, ec);
    if (trusted != nullptr && !ec && trusted->inside_prefix(dir)) {
      dirs.push_back(dir);
    } else {
      SPDLOG_WARN(
          "sealed: ignoring $GTOPT_PLUGIN_DIR={}: not inside the install "
          "described by the signed install manifest",
          env_dir);
    }
  }
  if (auto pinned = pinned_plugin_directory(exe_dir); !pinned.empty()) {
    dirs.push_back(std::move(pinned));
  }
  return dirs;
}

std::expected<void*, std::string> dlopen_running(const fs::path& path,
                                                 int flags)
{
  const auto& trusted = running_trusted_files();
  if (!trusted) {
    return std::unexpected(trusted.error());
  }
  return dlopen_verified(path, *trusted, flags);
}

}  // namespace gtopt::sealed
