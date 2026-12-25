/**
 * @file      sealed_loader.hpp
 * @brief     Verified dlopen for a sealed gtopt: manifest-listed files only,
 *            loaded from the verified file descriptor
 * @date      2026-12-02
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * In sealed mode (`sealed::active()`) every external module — solver,
 * NLP and sparse-LU plugins — is loaded through `dlopen_verified`:
 *
 *  1. the path and every directory above it are checked with `lstat`: no
 *     symbolic link, owner root or the user gtopt runs as, not writable
 *     by group or others; the file is a regular file;
 *  2. it must be a subject of the signed install manifest (the running
 *     install's `install-manifest.json`; a broken signature refuses
 *     everything, and so does a missing or untrusted one unless
 *     `$GTOPT_SEALED_REQUIRE_SIGNATURE=0` opts out, #1214 H11);
 *  3. it is opened `O_RDONLY | O_NOFOLLOW | O_CLOEXEC`, `fstat`ed (same
 *     inode as step 1, same ownership rules) and hashed **from that
 *     descriptor**; the SHA-256 must equal the manifest's;
 *  4. its `DT_NEEDED` libraries that the manifest lists (the site's
 *     vendor solver library, ...) are verified and loaded first, the
 *     same way; a needed library inside the install that the manifest
 *     does not list is refused;
 *  5. it is loaded with `dlopen("/proc/<pid>/fd/<n>")` of the verified
 *     descriptor: replacing the file after step 3 cannot change what is
 *     loaded (no time-of-check / time-of-use gap).
 *
 * Residual risk (documented in docs/security/sealed-install.md): the
 * libraries the dynamic loader resolves by itself (glibc, libstdc++, a
 * vendor library's own unlisted dependencies) are not hashed; they come
 * from root-owned system directories with `LD_*` cleared by the service.
 */

#pragma once

#include <expected>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gtopt::sealed
{

/// A sealed install refuses every module unless a key of the release
/// trust directory verifies its install manifest (#1214 H11).  `0` /
/// `false` / `off` / `no` opts out: an unsigned or untrusted manifest is
/// then accepted with a warning (a broken signature never is).  Unset,
/// empty, `1` / `true` / `on` / `yes` or an unparsable value: required.
inline constexpr std::string_view require_signature_env =
    "GTOPT_SEALED_REQUIRE_SIGNATURE";

/// Whether a sealed gtopt requires a verified install manifest when
/// `$GTOPT_SEALED_REQUIRE_SIGNATURE` is @p env_value (nullptr = unset):
/// true unless the value is an explicit opt-out (`0` / `false` / `off` /
/// `no`); an unparsable value fails closed (true, with a warning).
[[nodiscard]] bool require_signature_for(const char* env_value);

/// The files a sealed gtopt may load: the subjects of the signed install
/// manifest, by absolute (lexically normal) path.
struct TrustedFiles
{
  std::filesystem::path manifest {};
  std::filesystem::path prefix {};
  std::string signature {"unsigned"};
  std::map<std::filesystem::path, std::string> sha256 {};

  /// Manifest digest of @p abs_path, or null when it is not listed.
  [[nodiscard]] const std::string* digest_of(
      const std::filesystem::path& abs_path) const;
  /// The manifest subject whose file name is @p name (a `DT_NEEDED`
  /// soname), or an empty path.
  [[nodiscard]] std::filesystem::path find_by_name(std::string_view name) const;
  /// True when @p abs_path lies inside the install prefix.
  [[nodiscard]] bool inside_prefix(const std::filesystem::path& abs_path) const;
};

/// Read @p manifest_path (signature checked against @p trust_dir) into
/// the trusted file list.  @p require_signature: only a `verified`
/// signature is accepted; the refusal names what is missing and the
/// `$GTOPT_SEALED_REQUIRE_SIGNATURE=0` opt-out.  Without it an unsigned or
/// untrusted manifest is accepted with a warning naming the opt-out.
[[nodiscard]] std::expected<TrustedFiles, std::string> load_trusted_files(
    const std::filesystem::path& manifest_path,
    const std::filesystem::path& trust_dir,
    bool require_signature);

/// The trusted files of the running install (read once, cached), or why
/// there are none (a build tree, a broken signature, ...).
[[nodiscard]] const std::expected<TrustedFiles, std::string>&
running_trusted_files();

/// Unit tests only: replace (or with `std::nullopt` restore) the trusted
/// file list `running_trusted_files()` returns.
void set_trusted_files_for_testing(std::optional<TrustedFiles> files);

/// Why @p abs_path may not be loaded by a sealed gtopt running as
/// @p euid (a symbolic link, a non-regular file, an owner other than root
/// or @p euid, group- or world-writable — the file or any directory
/// above it), or "" when it may.
[[nodiscard]] std::string path_security_problem(
    const std::filesystem::path& abs_path, unsigned euid);

/// Steps 1–2 of the file comment, without reading the file: why a sealed
/// gtopt running as @p euid may not load @p path (an insecure path, or a
/// file the install manifest does not list), or "" when it may.  The
/// loaders run it before any other check opens or parses the file, so an
/// unlisted file is refused as such (with `refusal_marker`), never by a
/// later, unrelated check.
[[nodiscard]] std::string listing_problem(const std::filesystem::path& path,
                                          const TrustedFiles& trusted,
                                          unsigned euid);

/// `listing_problem` against the running install's trusted files
/// (`running_trusted_files()`); why there are none when there are none.
[[nodiscard]] std::string running_listing_problem(
    const std::filesystem::path& path);

/// An open, verified file: the descriptor is closed on destruction.
class VerifiedFile
{
public:
  VerifiedFile() = default;
  VerifiedFile(int fd, std::filesystem::path path, std::string sha256);
  VerifiedFile(const VerifiedFile&) = delete;
  VerifiedFile& operator=(const VerifiedFile&) = delete;
  VerifiedFile(VerifiedFile&& other) noexcept;
  VerifiedFile& operator=(VerifiedFile&& other) noexcept;
  ~VerifiedFile();

  [[nodiscard]] int fd() const noexcept { return m_fd_; }
  /// Give up ownership of the descriptor (the caller closes it).
  [[nodiscard]] int release() noexcept { return std::exchange(m_fd_, -1); }
  [[nodiscard]] const std::filesystem::path& path() const noexcept
  {
    return m_path_;
  }
  [[nodiscard]] const std::string& sha256() const noexcept { return m_sha_; }
  /// `/proc/<pid>/fd/<n>`: what `dlopen` opens.
  [[nodiscard]] std::string proc_path() const;

private:
  int m_fd_ {-1};
  std::filesystem::path m_path_ {};
  std::string m_sha_ {};
};

/// Steps 1–3 of the file comment for @p path.
[[nodiscard]] std::expected<VerifiedFile, std::string> open_verified(
    const std::filesystem::path& path,
    const TrustedFiles& trusted,
    unsigned euid);

/// `dlopen` of an already verified file through its descriptor.  The
/// descriptor is kept open for the process lifetime (the mapping's
/// link-map name is `/proc/<pid>/fd/<n>`, resolved later by the identity
/// checks), so @p file gives up ownership of it on success.
[[nodiscard]] std::expected<void*, std::string> dlopen_fd(VerifiedFile& file,
                                                          int flags);

/// Libraries that the library named @p file_name dlopen()s by name at
/// run time through its own `$ORIGIN` RUNPATH (not `DT_NEEDED`):
/// `libhighs.so*` -> `libhighs_extras.so` (HiPO).  A verified library is
/// mapped from `/proc/<pid>/fd/<n>`, where `$ORIGIN` no longer names its
/// directory, so `dlopen_verified` verifies and loads the manifest-listed
/// companions first; the later dlopen by name then matches the loaded
/// object by its soname.  Mirrors `DLOPEN_COMPANIONS` of
/// tools/sealed_package.py, which packages them.
[[nodiscard]] std::vector<std::string_view> dlopen_companions(
    std::string_view file_name);

/// Steps 1–5: verify @p path and its manifest-listed dependencies and
/// load it.  Returns the `dlopen` handle or why it was refused.
[[nodiscard]] std::expected<void*, std::string> dlopen_verified(
    const std::filesystem::path& path, const TrustedFiles& trusted, int flags);

/// Directories a sealed gtopt searches for plugins: the install's pinned
/// plugin directory (`pinned_plugin_directory(exe_dir)`), preceded by
/// @p env_dir (`$GTOPT_PLUGIN_DIR`) only when @p trusted is set and
/// @p env_dir lies inside its install prefix; otherwise @p env_dir is
/// ignored (with a warning).  No other directory is searched.
[[nodiscard]] std::vector<std::filesystem::path> plugin_search_dirs(
    std::string_view env_dir,
    const std::filesystem::path& exe_dir,
    const TrustedFiles* trusted);

/// `dlopen_verified` against the running install's trusted files
/// (`running_trusted_files()`); refused when there are none.
[[nodiscard]] std::expected<void*, std::string> dlopen_running(
    const std::filesystem::path& path, int flags);

}  // namespace gtopt::sealed
