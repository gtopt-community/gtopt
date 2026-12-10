/**
 * @file      cut_seal.cpp
 * @brief     Sealed cascade hand-off cut files (part 2)
 * @date      2026-11-30
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <array>
#include <cerrno>
#include <charconv>
#include <filesystem>
#include <format>
#include <fstream>
#include <stdexcept>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/cut_seal.hpp>
#include <gtopt/platform/platform.hpp>
#include <gtopt/platform/posix_io.hpp>
#include <sodium.h>

namespace gtopt
{

namespace
{

[[nodiscard]] bool sodium_ok() noexcept
{
  static const bool ok = ::sodium_init() >= 0;
  return ok;
}

[[nodiscard]] std::string to_hex(const unsigned char* p, std::size_t n)
{
  static constexpr std::string_view digits = "0123456789abcdef";
  std::string s;
  s.reserve(2 * n);
  for (std::size_t i = 0; i < n; ++i) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const auto b = p[i];
    s.push_back(digits[b >> 4U]);
    s.push_back(digits[b & 0xFU]);
  }
  return s;
}

[[nodiscard]] std::string errno_text()
{
  // Thread-safe (strerror_r), unlike std::strerror: seals are written
  // from worker threads.
  return std::error_code {errno, std::generic_category()}.message();
}

void fsync_dir(const std::filesystem::path& dir)
{
  // Windows: a directory cannot be opened (open_fd fails) and needs no
  // sync: the MoveFileExW rename already wrote through.
  const int fd = platform::open_fd(
      dir, platform::o_rdonly | platform::o_directory | platform::o_cloexec);
  if (fd >= 0) {
    std::ignore = platform::fsync_fd(fd);
    platform::close_fd(fd);
  }
}

/// Sidecars are a handful of short lines; anything larger is refused.
constexpr std::size_t max_sidecar_bytes = 4096;
/// Read chunk of the streamed file MAC.
constexpr std::size_t mac_chunk_bytes = std::size_t {1} << 20U;
/// `crypto_kdf` context of the file-MAC subkey (exactly 8 bytes; a NUL-
/// terminated array because libsodium takes `const char ctx[8]`).
constexpr std::array<char, 9> file_mac_kdf_context {"gtcutsl2"};
constexpr std::uint64_t file_mac_kdf_id = 1;

[[nodiscard]] const unsigned char* as_uchar(std::string_view s) noexcept
{
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  return reinterpret_cast<const unsigned char*>(s.data());
}

/// Streaming keyed BLAKE2b-256 of the `file` seal; wipes its state.
class FileMac
{
public:
  FileMac(const std::array<std::uint8_t, 32>& subkey,
          std::string_view run_id,
          std::string_view kind_tag)
  {
    ::crypto_generichash_init(
        &m_state_, subkey.data(), subkey.size(), crypto_generichash_BYTES);
    const char nul = '\0';
    update(seal_file_mac_domain);
    update(std::string_view {&nul, 1});
    update(run_id);
    update(std::string_view {&nul, 1});
    update(kind_tag);
    update(std::string_view {&nul, 1});
  }
  FileMac(const FileMac&) = delete;
  FileMac(FileMac&&) = delete;
  auto operator=(const FileMac&) -> FileMac& = delete;
  auto operator=(FileMac&&) -> FileMac& = delete;
  ~FileMac() { ::sodium_memzero(&m_state_, sizeof m_state_); }

  void update(std::string_view s)
  {
    ::crypto_generichash_update(&m_state_, as_uchar(s), s.size());
  }
  void update(std::span<const std::uint8_t> b)
  {
    ::crypto_generichash_update(&m_state_, b.data(), b.size());
    m_size_ += b.size();
  }

  /// Bind the byte count (8 little-endian bytes) and finish.
  [[nodiscard]] std::string final_hex()
  {
    std::array<unsigned char, 8> le {};
    for (std::size_t i = 0; i < le.size(); ++i) {
      // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
      le[i] = static_cast<unsigned char>((m_size_ >> (8U * i)) & 0xFFU);
    }
    ::crypto_generichash_update(&m_state_, le.data(), le.size());
    std::array<unsigned char, crypto_generichash_BYTES> out {};
    ::crypto_generichash_final(&m_state_, out.data(), out.size());
    return to_hex(out.data(), out.size());
  }

  [[nodiscard]] std::uint64_t size() const noexcept { return m_size_; }

private:
  crypto_generichash_state m_state_ {};
  std::uint64_t m_size_ {0};
};

/// Wipes a subkey on scope exit.
class SubkeyWipe
{
public:
  explicit SubkeyWipe(std::array<std::uint8_t, 32>& key) noexcept
      : m_key_(key)
  {
  }
  SubkeyWipe(const SubkeyWipe&) = delete;
  SubkeyWipe(SubkeyWipe&&) = delete;
  auto operator=(const SubkeyWipe&) -> SubkeyWipe& = delete;
  auto operator=(SubkeyWipe&&) -> SubkeyWipe& = delete;
  ~SubkeyWipe() { ::sodium_memzero(m_key_.data(), m_key_.size()); }

private:
  std::array<std::uint8_t, 32>& m_key_;
};

/// Kind + run id checks of a parsed sidecar against @p key.
[[nodiscard]] std::expected<void, std::string> check_sidecar_identity(
    const CutSealSidecar& sc, const CutSealKey& key)
{
  const auto expected_tag = seal_kind_tag(key.digest());
  const bool known = sc.kind == seal_kind_tag(CutSealDigest::file)
      || sc.kind == seal_kind_tag(CutSealDigest::rows);
  if (!known) {
    return std::unexpected(
        std::format("unknown digest kind '{}' in the seal sidecar (this run "
                    "seals with '{}'): refused",
                    sc.kind,
                    expected_tag));
  }
  if (sc.kind != expected_tag || key.digest() != CutSealDigest::file) {
    return std::unexpected(
        std::format("digest kind mismatch: the seal sidecar records '{}', "
                    "this run seals with '{}': refused",
                    sc.kind,
                    expected_tag));
  }
  if (sc.run_id != key.run_id()) {
    return std::unexpected(
        std::format("stale cut file from another run (run id '{}', this run "
                    "'{}'): refused",
                    sc.run_id,
                    key.run_id()));
  }
  return {};
}

/// Size + MAC checks (constant-time MAC compare).
[[nodiscard]] std::expected<void, std::string> check_sidecar_mac(
    const CutSealSidecar& sc, std::string_view mac, std::uint64_t size)
{
  if (sc.size != size) {
    return std::unexpected(
        std::format("size mismatch: sealed {} bytes, the file has {} "
                    "(truncated or appended)",
                    sc.size,
                    size));
  }
  if (sc.mac.size() != mac.size()
      || ::sodium_memcmp(sc.mac.data(), mac.data(), mac.size()) != 0)
  {
    return std::unexpected(
        "file MAC mismatch: the bytes differ from what this run's cascade "
        "wrote (edited, corrupted or forged)");
  }
  return {};
}

[[nodiscard]] auto load_sidecar_for(const std::filesystem::path& path,
                                    const CutSealKey& key)
    -> std::expected<CutSealSidecar, std::string>
{
  if (key.digest() != CutSealDigest::file) {
    return std::unexpected(
        std::format("this run seals with '{}': there is no file seal to verify",
                    seal_kind_tag(key.digest())));
  }
  auto sc = read_seal_sidecar(path);
  if (!sc) {
    return std::unexpected(std::move(sc.error()));
  }
  if (!sc->has_value()) {
    return std::unexpected(std::format(
        "unsealed file where a sealed cascade hand-off was expected (no "
        "seal sidecar {})",
        seal_sidecar_path(path).string()));
  }
  auto out = std::move(**sc);
  if (auto ok = check_sidecar_identity(out, key); !ok) {
    return std::unexpected(std::move(ok.error()));
  }
  return out;
}

}  // namespace

CutSealKey CutSealKey::generate(CutSealDigest digest)
{
  if (!sodium_ok()) {
    throw std::runtime_error("libsodium initialisation failed");
  }
  CutSealKey k;
  ::randombytes_buf(k.m_key_.data(), k.m_key_.size());
  std::array<unsigned char, 16> id {};
  ::randombytes_buf(id.data(), id.size());
  k.m_run_id_ = to_hex(id.data(), id.size());
  k.m_digest_ = digest;
  return k;
}

CutSealKey::CutSealKey(const std::array<std::uint8_t, 32>& key,
                       std::string run_id,
                       CutSealDigest digest)
    : m_key_(key)
    , m_run_id_(std::move(run_id))
    , m_digest_(digest)
{
}

CutSealKey::CutSealKey(CutSealKey&& other) noexcept
    : m_key_(other.m_key_)
    , m_run_id_(std::move(other.m_run_id_))
    , m_digest_(other.m_digest_)
{
  ::sodium_memzero(other.m_key_.data(), other.m_key_.size());
}

auto CutSealKey::operator=(CutSealKey&& other) noexcept -> CutSealKey&
{
  if (this != &other) {
    m_key_ = other.m_key_;
    m_run_id_ = std::move(other.m_run_id_);
    m_digest_ = other.m_digest_;
    ::sodium_memzero(other.m_key_.data(), other.m_key_.size());
  }
  return *this;
}

CutSealKey::~CutSealKey()
{
  ::sodium_memzero(m_key_.data(), m_key_.size());
}

std::string CutSealKey::hmac_hex(std::string_view message) const
{
  std::array<unsigned char, crypto_auth_hmacsha256_BYTES> mac {};
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  const auto* msg = reinterpret_cast<const unsigned char*>(message.data());
  ::crypto_auth_hmacsha256(mac.data(), msg, message.size(), m_key_.data());
  return to_hex(mac.data(), mac.size());
}

bool CutSealKey::verify(std::string_view message,
                        std::string_view hmac_hex) const
{
  const auto expected = this->hmac_hex(message);
  if (hmac_hex.size() != expected.size()) {
    return false;
  }
  return ::sodium_memcmp(expected.data(), hmac_hex.data(), expected.size())
      == 0;
}

std::array<std::uint8_t, 32> CutSealKey::file_mac_subkey() const
{
  if (!sodium_ok()) {
    throw std::runtime_error("libsodium initialisation failed");
  }
  static_assert(file_mac_kdf_context.size() - 1 == crypto_kdf_CONTEXTBYTES);
  static_assert(crypto_kdf_KEYBYTES == 32);
  std::array<std::uint8_t, 32> sub {};
  ::crypto_kdf_derive_from_key(sub.data(),
                               sub.size(),
                               file_mac_kdf_id,
                               file_mac_kdf_context.data(),
                               m_key_.data());
  return sub;
}

std::string CutSealKey::file_mac_hex(std::span<const std::uint8_t> bytes,
                                     std::string_view kind_tag) const
{
  auto sub = file_mac_subkey();
  const SubkeyWipe wipe {sub};
  FileMac mac {sub, m_run_id_, kind_tag};
  mac.update(bytes);
  return mac.final_hex();
}

auto CutSealKey::file_mac_hex(const std::filesystem::path& path,
                              std::string_view kind_tag) const
    -> std::expected<std::pair<std::string, std::uint64_t>, std::string>
{
  const int fd = platform::open_fd(
      path, platform::o_rdonly | platform::o_cloexec | platform::o_nofollow);
  if (fd < 0) {
    return std::unexpected(
        std::format("cannot open {}: {}", path.string(), errno_text()));
  }
  if (!platform::fd_is_regular_file(fd)) {
    platform::close_fd(fd);
    return std::unexpected(
        std::format("{}: not a regular file", path.string()));
  }
  auto sub = file_mac_subkey();
  const SubkeyWipe wipe {sub};
  FileMac mac {sub, m_run_id_, kind_tag};
  std::vector<std::uint8_t> buf(mac_chunk_bytes);
  while (true) {
    const auto n = platform::read_fd(fd, buf.data(), buf.size());
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      const auto msg = errno_text();
      platform::close_fd(fd);
      return std::unexpected(std::format("read {}: {}", path.string(), msg));
    }
    if (n == 0) {
      break;
    }
    mac.update(std::span {buf}.first(static_cast<std::size_t>(n)));
  }
  platform::close_fd(fd);
  const auto size = mac.size();
  return std::pair {mac.final_hex(), size};
}

std::filesystem::path seal_sidecar_path(const std::filesystem::path& path)
{
  auto p = path;
  p += std::string {seal_sidecar_suffix};
  return p;
}

auto read_seal_sidecar(const std::filesystem::path& path)
    -> std::expected<std::optional<CutSealSidecar>, std::string>
{
  const auto sidecar = seal_sidecar_path(path);
  // lstat(2) semantics: the sidecar itself, never a symlink's target.
  std::error_code lec;
  const auto lst = std::filesystem::symlink_status(sidecar, lec);
  if (lec || !std::filesystem::exists(lst)) {
    if (!lec || lec == std::errc::no_such_file_or_directory) {
      return std::optional<CutSealSidecar> {};
    }
    return std::unexpected(
        std::format("cannot stat {}: {}", sidecar.string(), lec.message()));
  }
  if (!std::filesystem::is_regular_file(lst)) {
    return std::unexpected(
        std::format("seal sidecar {} is not a regular file", sidecar.string()));
  }
  const auto sidecar_size = std::filesystem::file_size(sidecar, lec);
  if (lec) {
    return std::unexpected(
        std::format("cannot stat {}: {}", sidecar.string(), lec.message()));
  }
  if (std::cmp_greater(sidecar_size, max_sidecar_bytes)) {
    return std::unexpected(
        std::format("seal sidecar {} is too large ({} bytes)",
                    sidecar.string(),
                    sidecar_size));
  }
  std::ifstream in(sidecar, std::ios::binary);
  if (!in) {
    return std::unexpected(
        std::format("cannot read seal sidecar {}", sidecar.string()));
  }
  std::string line;
  if (!std::getline(in, line) || line != seal_sidecar_header) {
    return std::unexpected(
        std::format("seal sidecar {}: unknown format (first line is not '{}')",
                    sidecar.string(),
                    seal_sidecar_header));
  }
  CutSealSidecar sc;
  std::array<bool, 4> seen {};
  while (std::getline(in, line)) {
    const auto eq = line.find('=');
    if (eq == std::string::npos) {
      return std::unexpected(std::format(
          "seal sidecar {}: malformed line '{}'", sidecar.string(), line));
    }
    const std::string_view k {line.data(), eq};
    const std::string_view v {std::string_view {line}.substr(eq + 1)};
    std::size_t slot = 0;
    if (k == "kind") {
      sc.kind = v;
      slot = 0;
    } else if (k == "run_id") {
      sc.run_id = v;
      slot = 1;
    } else if (k == "size") {
      const auto r = std::from_chars(v.data(), v.data() + v.size(), sc.size);
      if (r.ec != std::errc {} || r.ptr != v.data() + v.size()) {
        return std::unexpected(
            std::format("seal sidecar {}: bad size '{}'", sidecar.string(), v));
      }
      slot = 2;
    } else if (k == "mac") {
      sc.mac = v;
      slot = 3;
    } else {
      return std::unexpected(std::format(
          "seal sidecar {}: unknown field '{}'", sidecar.string(), k));
    }
    if (seen.at(slot)) {
      return std::unexpected(std::format(
          "seal sidecar {}: duplicate field '{}'", sidecar.string(), k));
    }
    seen.at(slot) = true;
  }
  if (!seen[0] || !seen[1] || !seen[2] || !seen[3]) {
    return std::unexpected(
        std::format("seal sidecar {}: missing kind / run_id / size / mac",
                    sidecar.string()));
  }
  return std::optional {std::move(sc)};
}

std::expected<void, std::string> verify_file_seal(
    const std::filesystem::path& path,
    std::span<const std::uint8_t> bytes,
    const CutSealKey& key)
{
  auto sc = load_sidecar_for(path, key);
  if (!sc) {
    return std::unexpected(std::move(sc.error()));
  }
  if (sc->size != bytes.size()) {
    return check_sidecar_mac(*sc, {}, bytes.size());
  }
  const auto mac = key.file_mac_hex(bytes, sc->kind);
  return check_sidecar_mac(*sc, mac, bytes.size());
}

std::expected<void, std::string> verify_file_seal(
    const std::filesystem::path& path, const CutSealKey& key)
{
  auto sc = load_sidecar_for(path, key);
  if (!sc) {
    return std::unexpected(std::move(sc.error()));
  }
  auto mac = key.file_mac_hex(path, sc->kind);
  if (!mac) {
    return std::unexpected(std::move(mac.error()));
  }
  return check_sidecar_mac(*sc, mac->first, mac->second);
}

std::string seal_message(std::string_view run_id,
                         std::string_view digest,
                         std::uint64_t count)
{
  std::string m {"gtopt-cut-seal-v1"};
  m.push_back('\0');
  m += run_id;
  m.push_back('\0');
  m += digest;
  m.push_back('\0');
  m += std::format("{}", count);
  return m;
}

std::expected<void, std::string> atomic_private_write(
    const std::filesystem::path& final_path,
    const std::function<std::expected<void, std::string>(
        const std::filesystem::path& tmp)>& writer)
{
  std::error_code ec;
  if (std::filesystem::is_symlink(final_path, ec)) {
    return std::unexpected(std::format(
        "refusing to write {}: it is a symbolic link", final_path.string()));
  }
  const auto dir = final_path.has_parent_path() ? final_path.parent_path()
                                                : std::filesystem::path {"."};
  // A private temporary next to the target: O_EXCL with mode 0600 and a
  // random suffix (mkstemp semantics, portable through the platform
  // layer; Windows has no mkstemp).
  constexpr int max_tries = 100;
  std::filesystem::path tmp;
  int fd = -1;
  for (int i = 0; i < max_tries && fd < 0; ++i) {
    std::array<unsigned char, 6> rnd {};
    randombytes_buf(rnd.data(), rnd.size());
    tmp = dir
        / (final_path.filename().string() + ".tmp-"
           + to_hex(rnd.data(), rnd.size()));
    fd = platform::open_fd(tmp,
                           platform::o_wronly | platform::o_creat
                               | platform::o_excl | platform::o_cloexec
                               | platform::o_nofollow,
                           0600U);
    if (fd < 0 && errno != EEXIST) {
      break;
    }
  }
  if (fd < 0) {
    return std::unexpected(
        std::format("cannot create a private temporary for {}: {}",
                    final_path.string(),
                    errno_text()));
  }
  std::ignore = platform::fchmod_fd(fd, 0600U);
  platform::close_fd(fd);
  const auto cleanup = [&]
  {
    std::error_code rm_ec;
    std::filesystem::remove(tmp, rm_ec);
  };
  if (auto r = writer(tmp); !r) {
    cleanup();
    return r;
  }
  // flush the data before the rename makes it visible.  Windows: _commit
  // (FlushFileBuffers) needs a handle with write access and fails with
  // EBADF on a read-only one, so the reopen asks for write access there
  // (no O_TRUNC: the contents stay).  POSIX fsync works on O_RDONLY.
  constexpr platform::open_flags flush_access =
      platform::is_windows ? platform::o_wronly : platform::o_rdonly;
  const int wfd = platform::open_fd(
      tmp, flush_access | platform::o_cloexec | platform::o_nofollow);
  if (wfd < 0) {
    const auto msg = errno_text();
    cleanup();
    return std::unexpected(
        std::format("cannot reopen {}: {}", tmp.string(), msg));
  }
  if (!platform::fd_is_private_regular_file(wfd)) {
    platform::close_fd(wfd);
    cleanup();
    return std::unexpected(std::format(
        "{}: not a private regular file after writing", tmp.string()));
  }
  if (platform::fsync_fd(wfd) != 0) {
    const auto msg = errno_text();
    platform::close_fd(wfd);
    cleanup();
    return std::unexpected(std::format("fsync {}: {}", tmp.string(), msg));
  }
  platform::close_fd(wfd);
  if (std::filesystem::is_symlink(final_path, ec)) {
    cleanup();
    return std::unexpected(std::format(
        "refusing to write {}: it is a symbolic link", final_path.string()));
  }
  if (platform::rename_path(tmp, final_path) != 0) {
    const auto msg = errno_text();
    cleanup();
    return std::unexpected(std::format(
        "cannot rename {} to {}: {}", tmp.string(), final_path.string(), msg));
  }
  fsync_dir(dir);
  return {};
}

std::expected<void, std::string> sealed_private_write(
    const std::filesystem::path& final_path,
    const CutSealKey& key,
    const std::function<std::expected<void, std::string>(
        const std::filesystem::path& tmp)>& writer)
{
  if (key.digest() != CutSealDigest::file) {
    return atomic_private_write(final_path, writer);
  }
  const auto sidecar = seal_sidecar_path(final_path);
  const auto tag = seal_kind_tag(CutSealDigest::file);
  // A stale sidecar must never pair with the new bytes.
  std::error_code ec;
  std::filesystem::remove(sidecar, ec);
  std::string mac;
  std::uint64_t size = 0;
  auto written = atomic_private_write(
      final_path,
      [&](const std::filesystem::path& tmp) -> std::expected<void, std::string>
      {
        if (auto r = writer(tmp); !r) {
          return r;
        }
        // MAC of the private temporary, before the rename publishes it
        auto m = key.file_mac_hex(tmp, tag);
        if (!m) {
          return std::unexpected(std::move(m.error()));
        }
        mac = std::move(m->first);
        size = m->second;
        return {};
      });
  if (!written) {
    return written;
  }
  auto sealed = atomic_private_write(
      sidecar,
      [&](const std::filesystem::path& tmp) -> std::expected<void, std::string>
      {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << seal_sidecar_header << "\nkind=" << tag
            << "\nrun_id=" << key.run_id() << "\nsize=" << size
            << "\nmac=" << mac << '\n';
        out.close();
        if (!out) {
          return std::unexpected(
              std::format("cannot write the seal sidecar {}", tmp.string()));
        }
        return {};
      });
  if (!sealed) {
    std::filesystem::remove(final_path, ec);
    return sealed;
  }
  return {};
}

}  // namespace gtopt
