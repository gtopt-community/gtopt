/**
 * @file      sealed_file.cpp
 * @brief     The `gtseal` v1 container (see sealed_file.hpp)
 * @date      2026-12-02
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <format>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/sealed_file.hpp>
#include <gtopt/secure_file.hpp>
#include <sodium.h>

#ifndef _WIN32
#  include <unistd.h>
#endif

namespace gtopt::seal
{

namespace
{

constexpr std::array<unsigned char, 8> magic {
    'G', 'T', 'S', 'E', 'A', 'L', 0x00, 0x01};
constexpr unsigned char suite_v1 = 0x01;
constexpr std::size_t wrapped_bytes = key_bytes + crypto_box_SEALBYTES;
constexpr std::size_t stanza_bytes = key_id_bytes + wrapped_bytes;
constexpr std::size_t mac_bytes = 32;
constexpr std::size_t ss_header_bytes =
    crypto_secretstream_xchacha20poly1305_HEADERBYTES;
constexpr std::size_t abytes = crypto_secretstream_xchacha20poly1305_ABYTES;
constexpr std::string_view key_id_context = "gtopt-seal-keyid-v1";
constexpr std::array<char, crypto_kdf_CONTEXTBYTES> mac_context {
    'g', 't', 's', 'e', 'a', 'l', 'h', 'd'};
constexpr std::array<char, crypto_kdf_CONTEXTBYTES> payload_context {
    'g', 't', 's', 'e', 'a', 'l', 'p', 'l'};

static_assert(crypto_secretstream_xchacha20poly1305_KEYBYTES == key_bytes);
static_assert(crypto_box_PUBLICKEYBYTES == key_bytes);
static_assert(crypto_box_SECRETKEYBYTES == key_bytes);
static_assert(crypto_kdf_KEYBYTES == key_bytes);

/// 32 bytes in guarded memory, zeroed and freed on scope exit.
class GuardedKey
{
public:
  GuardedKey()
      : m_p_(static_cast<unsigned char*>(::sodium_malloc(key_bytes)))
  {
  }
  GuardedKey(const GuardedKey&) = delete;
  GuardedKey& operator=(const GuardedKey&) = delete;
  GuardedKey(GuardedKey&&) = delete;
  GuardedKey& operator=(GuardedKey&&) = delete;
  ~GuardedKey() { ::sodium_free(m_p_); }

  [[nodiscard]] bool ok() const noexcept { return m_p_ != nullptr; }
  [[nodiscard]] unsigned char* data() noexcept { return m_p_; }
  [[nodiscard]] const unsigned char* data() const noexcept { return m_p_; }

private:
  unsigned char* m_p_;
};

void put_u16(std::vector<unsigned char>& out, std::uint16_t v)
{
  out.push_back(static_cast<unsigned char>(v & 0xFFU));
  out.push_back(
      static_cast<unsigned char>((static_cast<unsigned>(v) >> 8U) & 0xFFU));
}

void put_u32(std::vector<unsigned char>& out, std::uint32_t v)
{
  for (unsigned s = 0; s < 32; s += 8) {
    out.push_back(static_cast<unsigned char>((v >> s) & 0xFFU));
  }
}

[[nodiscard]] std::uint32_t get_u32(std::span<const unsigned char> b) noexcept
{
  return static_cast<std::uint32_t>(b[0])
      | (static_cast<std::uint32_t>(b[1]) << 8U)
      | (static_cast<std::uint32_t>(b[2]) << 16U)
      | (static_cast<std::uint32_t>(b[3]) << 24U);
}

[[nodiscard]] std::array<unsigned char, key_id_bytes> key_id_raw(
    const PublicKey& pk)
{
  std::array<unsigned char, 32> h {};
  crypto_generichash_state st {};
  crypto_generichash_init(&st, nullptr, 0, h.size());
  // libsodium takes `const unsigned char*`; the context is ASCII text.
  // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
  const auto* ctx =
      reinterpret_cast<const unsigned char*>(key_id_context.data());
  // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
  crypto_generichash_update(&st, ctx, key_id_context.size());
  crypto_generichash_update(&st, pk.data(), pk.size());
  crypto_generichash_final(&st, h.data(), h.size());
  std::array<unsigned char, key_id_bytes> id {};
  std::copy_n(h.begin(), key_id_bytes, id.begin());
  return id;
}

[[nodiscard]] std::string to_hex(std::span<const unsigned char> b)
{
  std::string out((b.size() * 2) + 1, '\0');
  ::sodium_bin2hex(out.data(), out.size(), b.data(), b.size());
  out.pop_back();
  return out;
}

/// Parsed header with offsets into the sealed bytes.
struct ParsedHeader
{
  SealHeader info {};
  std::span<const unsigned char> stanzas {};
  std::span<const unsigned char> ss_header {};
  std::span<const unsigned char> mac {};
  std::span<const unsigned char> mac_input {};
  std::span<const unsigned char> payload {};
};

[[nodiscard]] std::expected<ParsedHeader, std::string> parse_header(
    std::span<const unsigned char> b)
{
  const auto fail = [](std::string_view why)
  { return std::unexpected(std::format("not a valid sealed file: {}", why)); };
  if (b.size() < magic.size() + 2 || !is_sealed(b)) {
    return fail("bad magic");
  }
  std::size_t pos = magic.size();
  if (b[pos] != suite_v1) {
    return fail(std::format("unknown suite {}", static_cast<int>(b[pos])));
  }
  pos += 2;  // suite + flags
  if (b.size() < pos + 2) {
    return fail("truncated header");
  }
  const std::size_t role_len = static_cast<std::size_t>(b[pos])
      | (static_cast<std::size_t>(b[pos + 1]) << 8U);
  pos += 2;
  if (role_len > max_role_bytes || b.size() < pos + role_len + 1) {
    return fail("bad role length");
  }
  ParsedHeader h;
  h.info.version = static_cast<int>(magic.back());
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  h.info.role.assign(reinterpret_cast<const char*>(b.data() + pos), role_len);
  pos += role_len;
  const std::size_t n = b[pos];
  pos += 1;
  if (n == 0 || n > max_recipients) {
    return fail("bad recipient count");
  }
  if (b.size() < pos + (n * stanza_bytes) + 4 + ss_header_bytes + mac_bytes) {
    return fail("truncated header");
  }
  h.stanzas = b.subspan(pos, n * stanza_bytes);
  for (std::size_t i = 0; i < n; ++i) {
    h.info.key_ids.push_back(
        to_hex(h.stanzas.subspan(i * stanza_bytes, key_id_bytes)));
  }
  pos += n * stanza_bytes;
  h.info.chunk_size = get_u32(b.subspan(pos, 4));
  pos += 4;
  if (h.info.chunk_size < min_chunk_size || h.info.chunk_size > max_chunk_size)
  {
    return fail("bad chunk size");
  }
  h.ss_header = b.subspan(pos, ss_header_bytes);
  pos += ss_header_bytes;
  h.mac_input = b.subspan(0, pos);
  h.mac = b.subspan(pos, mac_bytes);
  pos += mac_bytes;
  h.info.header_size = pos;
  h.payload = b.subspan(pos);
  h.info.payload_size = h.payload.size();
  if (h.payload.size() < abytes) {
    return fail("truncated payload");
  }
  return h;
}

/// Subkey @p id of @p file_key under @p ctx.
[[nodiscard]] bool derive(unsigned char* out,
                          std::uint64_t id,
                          const std::array<char, crypto_kdf_CONTEXTBYTES>& ctx,
                          const unsigned char* file_key) noexcept
{
  return ::crypto_kdf_derive_from_key(out, key_bytes, id, ctx.data(), file_key)
      == 0;
}

[[nodiscard]] bool header_mac(std::span<unsigned char, mac_bytes> out,
                              std::span<const unsigned char> input,
                              const unsigned char* file_key)
{
  GuardedKey mk;
  if (!mk.ok() || !derive(mk.data(), 1, mac_context, file_key)) {
    return false;
  }
  return ::crypto_generichash(out.data(),
                              out.size(),
                              input.data(),
                              input.size(),
                              mk.data(),
                              key_bytes)
      == 0;
}

[[nodiscard]] std::expected<std::string, std::string> base64_line(
    std::string_view text, std::string_view prefix)
{
  std::size_t start = 0;
  while (start <= text.size()) {
    auto end = text.find('\n', start);
    if (end == std::string_view::npos) {
      end = text.size();
    }
    auto line = text.substr(start, end - start);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
      line.remove_suffix(1);
    }
    if (line.starts_with(prefix)) {
      return std::string {line.substr(prefix.size())};
    }
    start = end + 1;
  }
  return std::unexpected(std::format("no '{}' line", prefix));
}

[[nodiscard]] bool decode_key(std::string_view b64, unsigned char* out)
{
  std::size_t len = 0;
  return ::sodium_base642bin(out,
                             key_bytes,
                             b64.data(),
                             b64.size(),
                             nullptr,
                             &len,
                             nullptr,
                             sodium_base64_VARIANT_ORIGINAL)
      == 0
      && len == key_bytes;
}

[[nodiscard]] std::string encode_key(const unsigned char* key)
{
  std::string out(
      sodium_base64_ENCODED_LEN(key_bytes, sodium_base64_VARIANT_ORIGINAL),
      '\0');
  ::sodium_bin2base64(
      out.data(), out.size(), key, key_bytes, sodium_base64_VARIANT_ORIGINAL);
  out.resize(std::strlen(out.c_str()));
  return out;
}

}  // namespace

bool sodium_ready() noexcept
{
  static const bool ok = ::sodium_init() >= 0;
  return ok;
}

std::string key_id_hex(const PublicKey& pk)
{
  (void)sodium_ready();
  return to_hex(key_id_raw(pk));
}

// ── SecretKey ───────────────────────────────────────────────────────────

SecretKey::SecretKey(SecretKey&& other) noexcept
    : m_key_(std::exchange(other.m_key_, nullptr))
    , m_pk_(other.m_pk_)
{
}

SecretKey& SecretKey::operator=(SecretKey&& other) noexcept
{
  if (this != &other) {
    ::sodium_free(m_key_);
    m_key_ = std::exchange(other.m_key_, nullptr);
    m_pk_ = other.m_pk_;
  }
  return *this;
}

SecretKey::~SecretKey()
{
  ::sodium_free(m_key_);
}

std::expected<SecretKey, std::string> SecretKey::from_bytes(
    std::span<const unsigned char> bytes)
{
  if (!sodium_ready()) {
    return std::unexpected(std::string {"libsodium initialisation failed"});
  }
  if (bytes.size() != key_bytes) {
    return std::unexpected(std::string {"secret key must be 32 bytes"});
  }
  SecretKey k;
  k.m_key_ = static_cast<unsigned char*>(::sodium_malloc(key_bytes));
  if (k.m_key_ == nullptr) {
    return std::unexpected(std::string {"cannot allocate secure memory"});
  }
  std::memcpy(k.m_key_, bytes.data(), key_bytes);
  ::crypto_scalarmult_base(k.m_pk_.data(), k.m_key_);
  return k;
}

SecretKey SecretKey::generate()
{
  (void)sodium_ready();
  std::array<unsigned char, key_bytes> raw {};
  ::randombytes_buf(raw.data(), raw.size());
  auto k = from_bytes(raw);
  ::sodium_memzero(raw.data(), raw.size());
  return k ? std::move(*k) : SecretKey {};
}

// ── PlainBuffer ─────────────────────────────────────────────────────────

PlainBuffer::PlainBuffer(std::size_t size)
    : m_data_(static_cast<unsigned char*>(
          ::sodium_malloc(std::max<std::size_t>(size, 1))))
    , m_size_(m_data_ != nullptr ? size : 0)
{
}

PlainBuffer::~PlainBuffer()
{
  ::sodium_free(m_data_);  // zeroes the whole allocation
}

// ── Container ───────────────────────────────────────────────────────────

bool is_sealed(std::span<const unsigned char> bytes) noexcept
{
  return bytes.size() >= magic.size()
      && std::equal(magic.begin(), magic.end(), bytes.begin());
}

std::expected<SealHeader, std::string> inspect(
    std::span<const unsigned char> sealed)
{
  auto h = parse_header(sealed);
  if (!h) {
    return std::unexpected(std::move(h.error()));
  }
  return std::move(h->info);
}

struct SealWriter::State
{
  std::vector<unsigned char> header {};
  std::array<unsigned char, mac_bytes> mac {};
  crypto_secretstream_xchacha20poly1305_state ss {};
  std::unique_ptr<PlainBuffer> pending {};
  std::size_t pending_len {0};
  std::uint32_t chunk_size {default_chunk_size};
  bool finished {false};

  State() = default;
  State(const State&) = delete;
  State& operator=(const State&) = delete;
  State(State&&) = delete;
  State& operator=(State&&) = delete;
  ~State() { ::sodium_memzero(&ss, sizeof ss); }

  void push(std::vector<unsigned char>& out, bool last)
  {
    const auto at = out.size();
    out.resize(at + pending_len + abytes);
    unsigned long long clen = 0;
    ::crypto_secretstream_xchacha20poly1305_push(
        &ss,
        out.data() + at,
        &clen,
        pending->data(),
        pending_len,
        mac.data(),
        mac.size(),
        last ? crypto_secretstream_xchacha20poly1305_TAG_FINAL : 0);
    out.resize(at + static_cast<std::size_t>(clen));
    ::sodium_memzero(pending->data(), pending_len);
    pending_len = 0;
  }
};

SealWriter::SealWriter(std::unique_ptr<State> st) noexcept
    : m_st_(std::move(st))
{
}
SealWriter::SealWriter(SealWriter&&) noexcept = default;
SealWriter& SealWriter::operator=(SealWriter&&) noexcept = default;
SealWriter::~SealWriter() = default;

std::expected<SealWriter, std::string> SealWriter::start(
    std::string_view role,
    std::span<const PublicKey> recipients,
    std::uint32_t chunk_size)
{
  if (!sodium_ready()) {
    return std::unexpected(std::string {"libsodium initialisation failed"});
  }
  if (recipients.empty() || recipients.size() > max_recipients) {
    return std::unexpected(
        std::format("1 to {} recipients required", max_recipients));
  }
  if (role.size() > max_role_bytes) {
    return std::unexpected(std::string {"role too long"});
  }
  if (chunk_size < min_chunk_size || chunk_size > max_chunk_size) {
    return std::unexpected(std::string {"bad chunk size"});
  }
  GuardedKey file_key;
  GuardedKey payload_key;
  if (!file_key.ok() || !payload_key.ok()) {
    return std::unexpected(std::string {"cannot allocate secure memory"});
  }
  ::crypto_secretstream_xchacha20poly1305_keygen(file_key.data());
  if (!derive(payload_key.data(), 2, payload_context, file_key.data())) {
    return std::unexpected(std::string {"key derivation failed"});
  }

  auto st = std::make_unique<State>();
  st->chunk_size = chunk_size;
  st->pending = std::make_unique<PlainBuffer>(chunk_size);
  if (st->pending->data() == nullptr) {
    return std::unexpected(std::string {"cannot allocate secure memory"});
  }
  auto& out = st->header;
  out.insert(out.end(), magic.begin(), magic.end());
  out.push_back(suite_v1);
  out.push_back(0x00);
  put_u16(out, static_cast<std::uint16_t>(role.size()));
  out.insert(out.end(), role.begin(), role.end());
  out.push_back(static_cast<unsigned char>(recipients.size()));
  for (const auto& pk : recipients) {
    const auto id = key_id_raw(pk);
    out.insert(out.end(), id.begin(), id.end());
    std::array<unsigned char, wrapped_bytes> wrapped {};
    if (::crypto_box_seal(wrapped.data(), file_key.data(), key_bytes, pk.data())
        != 0)
    {
      return std::unexpected(std::string {"cannot wrap the file key"});
    }
    out.insert(out.end(), wrapped.begin(), wrapped.end());
  }
  put_u32(out, chunk_size);
  std::array<unsigned char, ss_header_bytes> ssh {};
  ::crypto_secretstream_xchacha20poly1305_init_push(
      &st->ss, ssh.data(), payload_key.data());
  out.insert(out.end(), ssh.begin(), ssh.end());
  if (!header_mac(st->mac, out, file_key.data())) {
    return std::unexpected(std::string {"header MAC failed"});
  }
  out.insert(out.end(), st->mac.begin(), st->mac.end());
  return SealWriter {std::move(st)};
}

const std::vector<unsigned char>& SealWriter::header() const noexcept
{
  return m_st_->header;
}

bool SealWriter::finished() const noexcept
{
  return m_st_ == nullptr || m_st_->finished;
}

void SealWriter::update(std::span<const unsigned char> data,
                        std::vector<unsigned char>& out)
{
  auto& st = *m_st_;
  while (!data.empty()) {
    if (st.pending_len == st.chunk_size) {
      st.push(out, /*last=*/false);
    }
    const auto n = std::min(data.size(), st.chunk_size - st.pending_len);
    std::memcpy(st.pending->data() + st.pending_len, data.data(), n);
    st.pending_len += n;
    data = data.subspan(n);
  }
}

void SealWriter::finish(std::vector<unsigned char>& out)
{
  if (finished()) {
    return;
  }
  m_st_->push(out, /*last=*/true);
  m_st_->finished = true;
}

std::expected<std::vector<unsigned char>, std::string> seal(
    std::span<const unsigned char> plain,
    std::string_view role,
    std::span<const PublicKey> recipients,
    std::uint32_t chunk_size)
{
  auto w = SealWriter::start(role, recipients, chunk_size);
  if (!w) {
    return std::unexpected(std::move(w.error()));
  }
  std::vector<unsigned char> out = w->header();
  out.reserve(out.size() + plain.size()
              + (((plain.size() / chunk_size) + 1) * abytes));
  w->update(plain, out);
  w->finish(out);
  return out;
}

std::expected<std::shared_ptr<PlainBuffer>, std::string> open(
    std::span<const unsigned char> sealed,
    std::string_view expected_role,
    const SecretKey& key)
{
  if (!sodium_ready()) {
    return std::unexpected(std::string {"libsodium initialisation failed"});
  }
  if (!key.valid()) {
    return std::unexpected(std::string {"no decryption key"});
  }
  auto ph = parse_header(sealed);
  if (!ph) {
    return std::unexpected(std::move(ph.error()));
  }
  const auto& h = *ph;
  const auto my_id = key_id_raw(key.public_key());

  GuardedKey file_key;
  if (!file_key.ok()) {
    return std::unexpected(std::string {"cannot allocate secure memory"});
  }
  bool unwrapped = false;
  bool id_matched = false;
  const auto n = h.info.key_ids.size();
  for (std::size_t i = 0; i < n && !unwrapped; ++i) {
    const auto stanza = h.stanzas.subspan(i * stanza_bytes, stanza_bytes);
    if (!std::equal(my_id.begin(), my_id.end(), stanza.begin())) {
      continue;
    }
    id_matched = true;
    unwrapped = ::crypto_box_seal_open(file_key.data(),
                                       stanza.data() + key_id_bytes,
                                       wrapped_bytes,
                                       key.public_key().data(),
                                       key.data())
        == 0;
  }
  if (!unwrapped) {
    std::string ids;
    for (const auto& id : h.info.key_ids) {
      ids += ids.empty() ? id : ", " + id;
    }
    return std::unexpected(std::format(
        "{} (key id {}; the file is sealed to {})",
        id_matched ? "the file key cannot be unwrapped (tampered stanza?)"
                   : "not sealed to this key",
        key.key_id(),
        ids));
  }

  std::array<unsigned char, mac_bytes> mac {};
  if (!header_mac(mac, h.mac_input, file_key.data())
      || ::sodium_memcmp(mac.data(), h.mac.data(), mac_bytes) != 0)
  {
    return std::unexpected(
        std::string {"header authentication failed (tampered header)"});
  }
  if (h.info.role != expected_role) {
    return std::unexpected(
        std::format("role mismatch: the file is sealed as '{}', expected '{}'",
                    h.info.role,
                    expected_role));
  }

  GuardedKey payload_key;
  if (!payload_key.ok()
      || !derive(payload_key.data(), 2, payload_context, file_key.data()))
  {
    return std::unexpected(std::string {"key derivation failed"});
  }
  crypto_secretstream_xchacha20poly1305_state st {};
  if (::crypto_secretstream_xchacha20poly1305_init_pull(
          &st, h.ss_header.data(), payload_key.data())
      != 0)
  {
    return std::unexpected(std::string {"bad stream header"});
  }

  const std::size_t cchunk = std::size_t {h.info.chunk_size} + abytes;
  const std::size_t full = h.payload.size() / cchunk;
  const std::size_t rest = h.payload.size() % cchunk;
  const std::size_t nchunks = full + (rest > 0 ? 1 : 0);
  auto buf =
      std::make_shared<PlainBuffer>(h.payload.size() - (nchunks * abytes));
  if (buf->data() == nullptr) {
    return std::unexpected(std::string {"cannot allocate secure memory"});
  }
  std::size_t in = 0;
  std::size_t outpos = 0;
  bool final_seen = false;
  while (in < h.payload.size()) {
    if (final_seen) {
      return std::unexpected(
          std::string {"trailing data after the final chunk"});
    }
    const std::size_t clen = std::min(cchunk, h.payload.size() - in);
    unsigned long long mlen = 0;
    unsigned char tag = 0;
    if (clen < abytes
        || ::crypto_secretstream_xchacha20poly1305_pull(&st,
                                                        buf->data() + outpos,
                                                        &mlen,
                                                        &tag,
                                                        h.payload.data() + in,
                                                        clen,
                                                        mac.data(),
                                                        mac.size())
            != 0)
    {
      ::sodium_memzero(&st, sizeof st);
      return std::unexpected(
          std::format("payload authentication failed at byte {} (tampered or "
                      "corrupted chunk)",
                      h.info.header_size + in));
    }
    final_seen = tag == crypto_secretstream_xchacha20poly1305_TAG_FINAL;
    in += clen;
    outpos += static_cast<std::size_t>(mlen);
  }
  ::sodium_memzero(&st, sizeof st);
  if (!final_seen) {
    return std::unexpected(std::string {"truncated payload (no final chunk)"});
  }
  buf->shrink(outpos);
  return buf;
}

// ── Key files ───────────────────────────────────────────────────────────

std::string format_secret_key(const SecretKey& key)
{
  return std::format(
      "# gtopt-seal X25519 secret key, key id {} -- keep 0600, never share\n"
      "{}{}\n",
      key.key_id(),
      secret_key_prefix,
      encode_key(key.data()));
}

std::string format_public_key(const PublicKey& pk)
{
  return std::format("# gtopt-seal X25519 public key, key id {}\n{}{}\n",
                     key_id_hex(pk),
                     public_key_prefix,
                     encode_key(pk.data()));
}

std::expected<SecretKey, std::string> parse_secret_key(std::string_view text)
{
  if (!sodium_ready()) {
    return std::unexpected(std::string {"libsodium initialisation failed"});
  }
  auto line = base64_line(text, secret_key_prefix);
  if (!line) {
    return std::unexpected(
        std::format("not a gtopt-seal secret key: {}", line.error()));
  }
  GuardedKey raw;
  const bool ok = raw.ok() && decode_key(*line, raw.data());
  ::sodium_memzero(line->data(), line->size());
  if (!ok) {
    return std::unexpected(std::string {"malformed gtopt-seal secret key"});
  }
  return SecretKey::from_bytes(std::span {raw.data(), key_bytes});
}

std::expected<PublicKey, std::string> parse_public_key(std::string_view text)
{
  (void)sodium_ready();
  auto line = base64_line(text, public_key_prefix);
  if (!line) {
    return std::unexpected(
        std::format("not a gtopt-seal public key: {}", line.error()));
  }
  PublicKey pk {};
  if (!decode_key(*line, pk.data())) {
    return std::unexpected(std::string {"malformed gtopt-seal public key"});
  }
  return pk;
}

std::expected<SecretKey, std::string> load_secret_key_file(
    const std::filesystem::path& path)
{
  auto r = read_file_nofollow(path, max_key_file_bytes);
  if (!r) {
    return std::unexpected(std::format("decrypt key file: {}", r.error()));
  }
  const auto wipe = [&r]
  { ::sodium_memzero(r->content.data(), r->content.size()); };
#ifndef _WIN32
  if (r->owner) {
    const auto euid = static_cast<unsigned>(::geteuid());
    if (r->owner->uid != euid) {
      wipe();
      return std::unexpected(std::format(
          "decrypt key file {}: owned by uid {}, must be owned by uid {}",
          path.string(),
          r->owner->uid,
          euid));
    }
    if (r->owner->group_or_world_accessible) {
      wipe();
      return std::unexpected(std::format(
          "decrypt key file {}: group / world permission bits are set; "
          "chmod 600 it",
          path.string()));
    }
  }
#else
  warn_owner_check_skipped("decrypt key files");
#endif
  auto key = parse_secret_key(r->content);
  wipe();
  if (!key) {
    return std::unexpected(
        std::format("decrypt key file {}: {}", path.string(), key.error()));
  }
  return key;
}

std::expected<PublicKey, std::string> load_public_key_file(
    const std::filesystem::path& path)
{
  auto r = read_file_nofollow(path, max_key_file_bytes);
  if (!r) {
    return std::unexpected(std::format("public key file: {}", r.error()));
  }
  auto pk = parse_public_key(r->content);
  if (!pk) {
    return std::unexpected(
        std::format("public key file {}: {}", path.string(), pk.error()));
  }
  return *pk;
}

std::expected<std::vector<unsigned char>, std::string> read_sealed_file(
    const std::filesystem::path& path, std::size_t max_bytes)
{
  auto r = read_file_nofollow(path, max_bytes);
  if (!r) {
    return std::unexpected(std::move(r.error()));
  }
  return std::vector<unsigned char>(r->content.begin(), r->content.end());
}

}  // namespace gtopt::seal
