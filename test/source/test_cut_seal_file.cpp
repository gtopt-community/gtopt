// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_seal_file.cpp
 * @brief     `file` digest kind of the cascade cut seal: keyed BLAKE2b of
 *            the exact file bytes in a 0600 `<file>.seal` sidecar,
 *            verified before parsing; Parquet page CRC32 on cut files
 * @date      2026-12-02
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <tuple>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_options.hpp>
#include <gtopt/cut_audit_lp.hpp>
#include <gtopt/cut_seal.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_integrity_options.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_method.hpp>
#include <parquet/arrow/reader.h>
#include <sys/stat.h>

#include "json_parse_helpers.hpp"
#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

[[nodiscard]] std::string fseal_slurp(const fs::path& p)
{
  std::ifstream in(p, std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void fseal_spit(const fs::path& p, std::string_view text)
{
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out << text;
}

[[nodiscard]] unsigned fseal_mode(const fs::path& p)
{
  struct stat st {};
  REQUIRE(::stat(p.c_str(), &st) == 0);
  return st.st_mode & 07777U;
}

/// XOR one byte of @p p at @p offset with @p mask (in place).
void fseal_flip(const fs::path& p, std::size_t offset, unsigned char mask = 1)
{
  auto bytes = fseal_slurp(p);
  REQUIRE(offset < bytes.size());
  bytes[offset] =
      static_cast<char>(static_cast<unsigned char>(bytes[offset]) ^ mask);
  fseal_spit(p, bytes);
}

[[nodiscard]] std::span<const std::uint8_t> fseal_span(const std::string& s)
{
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()};
}

[[nodiscard]] CutSealKey fseal_key(std::uint8_t fill,
                                   std::string run_id,
                                   CutSealDigest digest = CutSealDigest::file)
{
  std::array<std::uint8_t, 32> k {};
  k.fill(fill);
  return CutSealKey {k, std::move(run_id), digest};
}

/// Replace the value of `field=` in the sidecar of @p data.
void fseal_edit_sidecar(const fs::path& data,
                        std::string_view field,
                        std::string_view value)
{
  const auto sc = seal_sidecar_path(data);
  std::istringstream in(fseal_slurp(sc));
  std::string out;
  std::string line;
  const auto prefix = std::string {field} + "=";
  while (std::getline(in, line)) {
    if (line.starts_with(prefix)) {
      line = prefix + std::string {value};
    }
    out += line + "\n";
  }
  fseal_spit(sc, out);
}

[[nodiscard]] std::expected<void, std::string> fseal_write_text(
    const fs::path& p, const CutSealKey& key, const std::string& text)
{
  return sealed_private_write(
      p,
      key,
      [&](const fs::path& tmp) -> std::expected<void, std::string>
      {
        fseal_spit(tmp, text);
        return {};
      });
}

/// Solved small SDDP case whose cuts the Parquet tests seal.
struct FsealCase
{
  fs::path dir;
  std::unique_ptr<PlanningLP> planning_lp;
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  std::vector<StoredCut> cuts;
  Planning planning;

  explicit FsealCase(const std::string& tag, bool page_checksum = true)
      : dir(test::unique_test_dir(tag))
      , planning(make_nphase_simple_hydro_planning(3))
  {
    planning.options.output_directory = (dir / "out").string();
    planning.options.method = MethodType::sddp;
    planning.options.integrity_options.cut_page_checksum = page_checksum;
    planning_lp = std::make_unique<PlanningLP>(Planning {planning});
    opts.max_iterations = 6;
    opts.convergence_tol = 1e-9;
    opts.enable_api = false;
    SDDPMethod sddp(*planning_lp, opts);
    REQUIRE(sddp.solve().has_value());
    const auto stored = sddp.stored_cuts();
    cuts.assign(stored.begin(), stored.end());
    REQUIRE_FALSE(cuts.empty());
  }

  /// Write the cuts to @p p, sealed with @p key (`file`: sidecar;
  /// `rows`: metadata); nullptr = plain write.
  [[nodiscard]] std::expected<void, std::string> write(
      const fs::path& p, const CutSealKey* key) const
  {
    if (key == nullptr) {
      auto r = save_cuts_parquet(cuts, *planning_lp, p.string());
      if (!r) {
        return std::unexpected(r.error().message);
      }
      return {};
    }
    const CutParquetWriteOptions extras {
        .manifest_json = {},
        .seal = key->digest() == CutSealDigest::rows ? key : nullptr,
    };
    return sealed_private_write(
        p,
        *key,
        [&](const fs::path& tmp) -> std::expected<void, std::string>
        {
          auto r = save_cuts_parquet(
              cuts, *planning_lp, tmp.string(), /*append_mode=*/false, extras);
          if (!r) {
            return std::unexpected(r.error().message);
          }
          return {};
        });
  }

  /// Load into a FRESH LP (re-loading into one LP would add the cuts
  /// twice).
  [[nodiscard]] auto load(const fs::path& p, const CutSealKey* key) const
  {
    PlanningLP target {Planning {planning}};
    SDDPMethod fresh(target, opts);
    return fresh.load_cuts(p.string(), CutLoadOptions {}, "seal test", key);
  }
};

/// Offset of the first occurrence of the 8 bytes of @p v in @p bytes.
[[nodiscard]] std::size_t fseal_find_double(const std::string& bytes, double v)
{
  std::array<char, sizeof(double)> b {};
  std::memcpy(b.data(), &v, sizeof v);
  const auto pos = bytes.find(std::string_view {b.data(), b.size()});
  REQUIRE(pos != std::string::npos);
  return pos;
}

[[nodiscard]] double fseal_first_rhs(const fs::path& p)
{
  auto in = arrow::io::ReadableFile::Open(p.string());
  REQUIRE(in.ok());
  auto r = parquet::arrow::OpenFile(*in, arrow::default_memory_pool());
  REQUIRE(r.ok());
  auto ot = (*r)->ReadTable();
  REQUIRE(ot.ok());
  const std::shared_ptr<arrow::Table>& t = *ot;
  const auto col = t->GetColumnByName("rhs");
  REQUIRE(col != nullptr);
  return std::static_pointer_cast<arrow::DoubleArray>(col->chunk(0))->Value(0);
}

}  // namespace

TEST_CASE("cut seal file: digest kinds and key")  // NOLINT
{
  CHECK(enum_from_name<CutSealDigest>("file").value_or(CutSealDigest::rows)
        == CutSealDigest::file);
  CHECK(enum_from_name<CutSealDigest>("rows").value_or(CutSealDigest::file)
        == CutSealDigest::rows);
  CHECK_FALSE(enum_from_name<CutSealDigest>("sha1").has_value());
  CHECK_THROWS(std::ignore =
                   require_enum<CutSealDigest>("cascade_cut_seal_digest", "x"));
  CHECK(seal_kind_tag(CutSealDigest::file) == "file-blake2b256");
  CHECK(seal_kind_tag(CutSealDigest::rows) == "rows-sha256");

  CHECK(CutSealKey::generate().digest() == CutSealDigest::file);
  CHECK(CutSealKey::generate(CutSealDigest::rows).digest()
        == CutSealDigest::rows);
  auto a = fseal_key(3, "r", CutSealDigest::rows);
  const CutSealKey b {std::move(a)};
  CHECK(b.digest() == CutSealDigest::rows);
  CHECK(b.run_id() == "r");
  CHECK(seal_sidecar_path("/x/c.parquet") == fs::path {"/x/c.parquet.seal"});
}

TEST_CASE("cut seal file: MAC binds bytes, size, run id, kind, key")  // NOLINT
{
  std::string data(1000, '\0');
  for (std::size_t i = 0; i < data.size(); ++i) {
    data[i] = static_cast<char>(((i * 131U) + 7U) & 0xFFU);
  }
  const auto key = fseal_key(0x21, "run-a");
  const auto tag = seal_kind_tag(CutSealDigest::file);
  const auto mac = key.file_mac_hex(fseal_span(data), tag);
  CHECK(mac.size() == 64);
  CHECK(mac == key.file_mac_hex(fseal_span(data), tag));  // deterministic

  SUBCASE("every single-bit flip changes the MAC")
  {
    std::size_t changed = 0;
    for (std::size_t i = 0; i < data.size(); ++i) {
      auto d = data;
      d[i] = static_cast<char>(static_cast<unsigned char>(d[i]) ^ 0x80U);
      changed += key.file_mac_hex(fseal_span(d), tag) != mac ? 1U : 0U;
    }
    CHECK(changed == data.size());
  }
  SUBCASE("size, run id, kind and key are bound")
  {
    CHECK(key.file_mac_hex(fseal_span(data.substr(0, 999)), tag) != mac);
    CHECK(key.file_mac_hex(fseal_span(data + std::string(1, '\0')), tag)
          != mac);
    CHECK(fseal_key(0x21, "run-b").file_mac_hex(fseal_span(data), tag) != mac);
    CHECK(key.file_mac_hex(fseal_span(data), "rows-sha256") != mac);
    CHECK(fseal_key(0x22, "run-a").file_mac_hex(fseal_span(data), tag) != mac);
    // the file MAC key is a KDF subkey, not the HMAC key: the same bytes
    // never give the same tag under both primitives
    CHECK(key.hmac_hex(data) != mac);
  }
  SUBCASE("the streamed MAC of a file equals the in-memory MAC")
  {
    const auto dir = test::unique_test_dir("cut_seal_file_mac");
    const auto p = dir / "data.bin";
    fseal_spit(p, data);
    const auto m = key.file_mac_hex(p, tag);
    REQUIRE(m.has_value());
    CHECK(m->first == mac);
    CHECK(m->second == data.size());
    // a symlink and a directory are refused
    const auto link = dir / "link.bin";
    fs::create_symlink(p, link);
    CHECK_FALSE(key.file_mac_hex(link, tag).has_value());
    CHECK_FALSE(key.file_mac_hex(dir, tag).has_value());
    // the message names the errno of the failed open(2) itself
    const auto missing = key.file_mac_hex(dir / "missing", tag);
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error().contains(
        std::error_code {ENOENT, std::generic_category()}.message()));
    const auto looped = key.file_mac_hex(link, tag);
    REQUIRE_FALSE(looped.has_value());
    CHECK(looped.error().contains(
        std::error_code {ELOOP, std::generic_category()}.message()));
  }
}

TEST_CASE("cut seal file: sealed write + verify on arbitrary bytes")  // NOLINT
{
  const auto dir = test::unique_test_dir("cut_seal_file_generic");
  const auto p = dir / "cuts.bin";
  std::string text;
  for (int i = 0; i < 300; ++i) {
    text += std::format("{},{},{:.17g}\n", i, i % 7, 0.1 * i);
  }
  const auto key = fseal_key(0x31, "run-x");
  REQUIRE(fseal_write_text(p, key, text).has_value());
  const auto sc_path = seal_sidecar_path(p);

  SUBCASE("data and sidecar are private, no temporary is left")
  {
    CHECK(fseal_mode(p) == 0600U);
    CHECK(fseal_mode(sc_path) == 0600U);
    std::size_t entries = 0;
    for ([[maybe_unused]] const auto& e : fs::directory_iterator(dir)) {
      ++entries;
    }
    CHECK(entries == 2);
    const auto sc = fseal_slurp(sc_path);
    CHECK(sc.starts_with("gtopt-cut-seal-v2\n"));
    CHECK(sc.contains("\nkind=file-blake2b256\n"));
    CHECK(sc.contains("\nrun_id=run-x\n"));
    CHECK(sc.contains(std::format("\nsize={}\n", text.size())));
    const auto parsed = read_seal_sidecar(p);
    REQUIRE(parsed.has_value());
    const auto sidecar = parsed.value_or(std::nullopt);
    REQUIRE(sidecar.has_value());
    CHECK(sidecar.value_or(CutSealSidecar {}).mac.size() == 64);
    CHECK(sidecar.value_or(CutSealSidecar {}).size == text.size());
  }
  SUBCASE("the writer's run verifies it, from disk and from memory")
  {
    CHECK(verify_file_seal(p, key).has_value());
    CHECK(verify_file_seal(p, fseal_span(text), key).has_value());
  }
  SUBCASE("every flipped byte is detected")
  {
    std::size_t detected = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
      auto d = text;
      d[i] = static_cast<char>(static_cast<unsigned char>(d[i]) ^ 0x01U);
      const auto r = verify_file_seal(p, fseal_span(d), key);
      if (!r && r.error().contains("file MAC mismatch")) {
        ++detected;
      }
    }
    CHECK(detected == text.size());
    fseal_flip(p, text.size() / 2);
    const auto r = verify_file_seal(p, key);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("file MAC mismatch"));
  }
  SUBCASE("truncation and an appended byte are detected")
  {
    for (const auto& d :
         {text.substr(0, text.size() - 1), std::string {}, text + "\n"})
    {
      const auto r = verify_file_seal(p, fseal_span(d), key);
      REQUIRE_FALSE(r.has_value());
      CHECK(r.error().contains("size mismatch"));
    }
    fseal_spit(p, text + "x");
    const auto r = verify_file_seal(p, key);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("size mismatch"));
  }
  SUBCASE("a size edited together with the bytes still fails the MAC")
  {
    const auto d = text + "9,9,9\n";
    fseal_spit(p, d);
    fseal_edit_sidecar(p, "size", std::format("{}", d.size()));
    const auto r = verify_file_seal(p, key);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("file MAC mismatch"));
  }
  SUBCASE("another run's key is refused as stale")
  {
    const auto r = verify_file_seal(p, CutSealKey::generate());
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("another run"));
  }
  SUBCASE("same run id, another key: MAC rejection")
  {
    const auto r = verify_file_seal(p, fseal_key(0x32, "run-x"));
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("file MAC mismatch"));
  }
  SUBCASE("a relabelled run id fails the MAC (the run id is bound)")
  {
    fseal_edit_sidecar(p, "run_id", "run-y");
    const auto r = verify_file_seal(p, fseal_key(0x31, "run-y"));
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("file MAC mismatch"));
  }
  SUBCASE("a wrong or unknown digest kind is refused")
  {
    fseal_edit_sidecar(p, "kind", "rows-sha256");
    auto r = verify_file_seal(p, key);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("digest kind mismatch"));
    fseal_edit_sidecar(p, "kind", "file-md5");
    r = verify_file_seal(p, key);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("unknown digest kind 'file-md5'"));
    // a rows key has no file seal to check
    r = verify_file_seal(p, fseal_key(0x31, "run-x", CutSealDigest::rows));
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("rows-sha256"));
  }
  SUBCASE("a missing, symlinked or malformed sidecar is refused")
  {
    const auto good = fseal_slurp(sc_path);
    fs::remove(sc_path);
    auto r = verify_file_seal(p, key);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("unsealed"));

    const auto elsewhere = dir / "elsewhere.seal";
    fseal_spit(elsewhere, good);
    fs::create_symlink(elsewhere, sc_path);
    r = verify_file_seal(p, key);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("not a regular file"));
    fs::remove(sc_path);

    const std::array<std::pair<std::string, std::string_view>, 6> bad {{
        {"gtopt-cut-seal-v1\n" + good.substr(good.find('\n') + 1),
         "unknown format"},
        {good + "mac=00\n", "duplicate field"},
        {good + "extra=1\n", "unknown field"},
        {good + "garbage\n", "malformed line"},
        {"gtopt-cut-seal-v2\nkind=file-blake2b256\n", "missing"},
        {good + std::string(5000, '#'), "too large"},
    }};
    for (const auto& [content, what] : bad) {
      fseal_spit(sc_path, content);
      r = verify_file_seal(p, key);
      REQUIRE_FALSE(r.has_value());
      CHECK_MESSAGE(r.error().contains(what), r.error());
    }
    fseal_spit(sc_path, good);
    fseal_edit_sidecar(p, "size", "12x");
    r = verify_file_seal(p, key);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("bad size"));
  }
  SUBCASE("a re-seal replaces the sidecar; a failed re-write leaves none")
  {
    const auto text2 = text + "300,6,30\n";
    REQUIRE(fseal_write_text(p, key, text2).has_value());
    CHECK(verify_file_seal(p, key).has_value());
    CHECK(fseal_slurp(p) == text2);
    const auto failed = sealed_private_write(
        p,
        key,
        [](const fs::path&) -> std::expected<void, std::string>
        { return std::unexpected("boom"); });
    REQUIRE_FALSE(failed.has_value());
    CHECK(fseal_slurp(p) == text2);  // the data file is untouched
    // ... but its seal is gone: never a stale seal next to other bytes
    const auto r = verify_file_seal(p, key);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("unsealed"));
  }
  SUBCASE("a rows key writes no sidecar")
  {
    const auto q = dir / "rows.bin";
    REQUIRE(
        fseal_write_text(q, fseal_key(0x31, "run-x", CutSealDigest::rows), "a")
            .has_value());
    CHECK(fs::exists(q));
    CHECK_FALSE(fs::exists(seal_sidecar_path(q)));
  }
}

TEST_CASE("cut seal file: text cut file")  // NOLINT
{
  const FsealCase c {"cut_seal_file_text"};
  const auto key = CutSealKey::generate();
  // the audited text twin (`export_text_cuts` writes it with its own
  // rename, so it is produced first and its bytes are sealed)
  const auto plain = c.dir / "export.csv";
  REQUIRE(cuts::export_text_cuts(c.cuts, *c.planning_lp, plain, "sddp")
              .has_value());
  const auto exported = fseal_slurp(plain);
  REQUIRE(exported.contains('\n'));
  const auto csv = c.dir / "cuts.csv";
  REQUIRE(fseal_write_text(csv, key, exported).has_value());
  CHECK(fseal_slurp(csv) == exported);
  CHECK(fseal_mode(csv) == 0600U);
  CHECK(fseal_mode(seal_sidecar_path(csv)) == 0600U);
  REQUIRE(verify_file_seal(csv, key).has_value());
  const auto text = fseal_slurp(csv);
  REQUIRE(text.size() > 100);
  for (const auto off : {std::size_t {0}, text.size() / 2, text.size() - 1}) {
    fseal_flip(csv, off);
    const auto r = verify_file_seal(csv, key);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("file MAC mismatch"));
    fseal_flip(csv, off);
  }
  CHECK(verify_file_seal(csv, key).has_value());
  fseal_spit(csv, text.substr(0, text.size() - 1));
  const auto r = verify_file_seal(csv, key);
  REQUIRE_FALSE(r.has_value());
  CHECK(r.error().contains("size mismatch"));
}

TEST_CASE("cut seal file: file-sealed SDDP Parquet cut files")  // NOLINT
{
  const FsealCase c {"cut_seal_file_parquet"};
  const auto key = CutSealKey::generate();
  const auto sealed = c.dir / "sealed.parquet";
  REQUIRE(c.write(sealed, &key).has_value());
  CHECK(fseal_mode(sealed) == 0600U);
  CHECK(fseal_mode(seal_sidecar_path(sealed)) == 0600U);
  const auto bytes = fseal_slurp(sealed);
  // no row seal in the metadata: the file kind does not format the rows
  CHECK_FALSE(bytes.contains("gtopt.cut_seal."));

  SUBCASE("the writing run loads it; a keyless load still works")
  {
    const auto r = c.load(sealed, &key);
    REQUIRE_MESSAGE(r.has_value(),
                    (r ? std::string {} : std::string {r.error().message}));
    CHECK(r->count > 0);
    const auto r2 = c.load(sealed, nullptr);
    CHECK_MESSAGE(r2.has_value(),
                  (r2 ? std::string {} : std::string {r2.error().message}));
  }
  SUBCASE("a flipped byte anywhere is refused before parsing")
  {
    std::vector<std::size_t> offsets {
        0,
        1,
        3,
        bytes.size() / 3,
        bytes.size() / 2,
        bytes.size() - 9,
        bytes.size() - 5,
        bytes.size() - 1,
    };
    for (std::size_t off = 7; off < bytes.size(); off += 97) {
      offsets.push_back(off);
    }
    for (const auto off : offsets) {
      fseal_flip(sealed, off);
      const auto r = c.load(sealed, &key);
      REQUIRE_FALSE(r.has_value());
      CHECK_MESSAGE(r.error().message.contains("cut seal: "), off);
      CHECK_MESSAGE(r.error().message.contains("file MAC mismatch"), off);
      fseal_flip(sealed, off);
    }
    CHECK(c.load(sealed, &key).has_value());
  }
  SUBCASE("truncation and an appended byte are refused")
  {
    fseal_spit(sealed, bytes.substr(0, bytes.size() - 1));
    auto r = c.load(sealed, &key);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.contains("size mismatch"));
    fseal_spit(sealed, bytes + std::string(1, '\0'));
    r = c.load(sealed, &key);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.contains("size mismatch"));
  }
  SUBCASE("wrong key, wrong run id, wrong digest kind")
  {
    const auto forger = fseal_key(0x44, key.run_id());
    auto r = c.load(sealed, &forger);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.contains("file MAC mismatch"));

    const auto other = CutSealKey::generate();
    r = c.load(sealed, &other);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.contains("another run"));

    // a rows-sealing run finds a file sidecar: kind mismatch
    const auto rows = fseal_key(0x44, key.run_id(), CutSealDigest::rows);
    r = c.load(sealed, &rows);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.contains("digest kind mismatch"));
    CHECK(r.error().message.contains("cut seal: "));

    fseal_edit_sidecar(sealed, "kind", "blake3");
    r = c.load(sealed, &key);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.contains("unknown digest kind 'blake3'"));
  }
  SUBCASE("a rows-sealed or unsealed file where a file seal is expected")
  {
    const auto rows_key = CutSealKey::generate(CutSealDigest::rows);
    const auto rows_file = c.dir / "rows.parquet";
    REQUIRE(c.write(rows_file, &rows_key).has_value());
    CHECK(c.load(rows_file, &rows_key).has_value());
    auto r = c.load(rows_file, &key);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.contains("unsealed"));

    const auto plain = c.dir / "plain.parquet";
    REQUIRE(c.write(plain, nullptr).has_value());
    r = c.load(plain, &key);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.contains("unsealed"));
  }
  SUBCASE("the Parquet writer refuses a file key (applied around it)")
  {
    const CutParquetWriteOptions extras {.manifest_json = {}, .seal = &key};
    const auto r = save_cuts_parquet(c.cuts,
                                     *c.planning_lp,
                                     (c.dir / "x.parquet").string(),
                                     /*append_mode=*/false,
                                     extras);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.contains("sealed_private_write"));
  }
}

TEST_CASE("cut seal file: flipped bytes under the rows digest")  // NOLINT
{
  // The rows kind detects a flipped data-page or footer byte (page CRC,
  // row digest, footer parse); it cannot see bytes that carry no row
  // content: the leading `PAR1` magic (Arrow never reads it) and the
  // footer's `created_by` string.  The file kind covers every byte.
  const FsealCase c {"cut_seal_file_rows_flip"};
  const auto rows_key = CutSealKey::generate(CutSealDigest::rows);
  const auto p = c.dir / "rows.parquet";
  REQUIRE(c.write(p, &rows_key).has_value());
  const auto bytes = fseal_slurp(p);
  const auto rhs_at = fseal_find_double(bytes, fseal_first_rhs(p));

  for (const auto off : {rhs_at, bytes.size() - 5, bytes.size() - 1}) {
    fseal_flip(p, off);
    CHECK_FALSE_MESSAGE(c.load(p, &rows_key).has_value(), off);
    fseal_flip(p, off);
  }
  const auto ok = c.load(p, &rows_key);
  REQUIRE_MESSAGE(ok.has_value(),
                  (ok ? std::string {} : std::string {ok.error().message}));

  const auto created_by = bytes.find("parquet-cpp-arrow");
  REQUIRE(created_by != std::string::npos);
  for (const auto off : {std::size_t {0}, created_by + 2}) {
    fseal_flip(p, off, 0x20);
    CHECK_MESSAGE(c.load(p, &rows_key).has_value(), off);  // not covered
    fseal_flip(p, off, 0x20);
  }

  const auto file_key = CutSealKey::generate();
  const auto q = c.dir / "file.parquet";
  REQUIRE(c.write(q, &file_key).has_value());
  const auto q_created_by = fseal_slurp(q).find("parquet-cpp-arrow");
  REQUIRE(q_created_by != std::string::npos);
  for (const auto off : {std::size_t {0}, q_created_by + 2}) {
    fseal_flip(q, off, 0x20);
    const auto r = c.load(q, &file_key);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.contains("file MAC mismatch"));
    fseal_flip(q, off, 0x20);
  }
}

TEST_CASE("cut seal file: Parquet page CRC32")  // NOLINT
{
  SUBCASE("a corrupted data page is reported as a CRC mismatch")
  {
    const FsealCase c {"cut_seal_file_crc"};
    const auto p = c.dir / "plain.parquet";
    REQUIRE(c.write(p, nullptr).has_value());
    REQUIRE(c.load(p, nullptr).has_value());
    const auto bytes = fseal_slurp(p);
    fseal_flip(p, fseal_find_double(bytes, fseal_first_rhs(p)));
    const auto r = c.load(p, nullptr);
    REQUIRE_FALSE(r.has_value());
    CHECK_MESSAGE(r.error().message.contains("Parquet page CRC32 mismatch"),
                  r.error().message);
    CHECK(r.error().message.contains(p.string()));
  }
  SUBCASE("cut_page_checksum = false: no CRC, the flip goes unnoticed")
  {
    const FsealCase c {"cut_seal_file_nocrc", /*page_checksum=*/false};
    const auto p = c.dir / "plain.parquet";
    REQUIRE(c.write(p, nullptr).has_value());
    const auto before = fseal_first_rhs(p);
    fseal_flip(p, fseal_find_double(fseal_slurp(p), before));
    CHECK(fseal_first_rhs(p) != before);
    CHECK(c.load(p, nullptr).has_value());
  }
}

TEST_CASE("cut seal file: options through JSON, merge and --set")  // NOLINT
{
  IntegrityOptions unset;
  CHECK_FALSE(unset.cascade_cut_seal_digest.has_value());
  CHECK(unset.effective_cut_page_checksum());  // default on

  IntegrityOptions set;
  set.cascade_cut_seal_digest = "rows";
  set.cut_page_checksum = false;
  const auto rt =
      daw::json::from_json<IntegrityOptions>(daw::json::to_json(set));
  CHECK(rt.cascade_cut_seal_digest.value_or("") == "rows");
  CHECK(rt.cut_page_checksum == false);
  CHECK_FALSE(rt.effective_cut_page_checksum());
  const auto text = daw::json::to_json(set);
  CHECK(text.contains("\"cascade_cut_seal_digest\""));
  CHECK(text.contains("\"cut_page_checksum\""));

  unset.merge(set);
  CHECK(unset.cascade_cut_seal_digest.value_or("") == "rows");
  CHECK(unset.cut_page_checksum == false);

  auto planning = gtopt::test_json::planning_from_json_strict(
      std::string_view {R"({"options": {"integrity_options":
          {"cascade_cut_seal_digest": "file"}}})"});
  auto& io = planning.options.integrity_options;
  CHECK(io.cascade_cut_seal_digest.value_or("") == "file");
  REQUIRE(apply_set_options(planning,
                            {"integrity_options.cascade_cut_seal_digest=rows",
                             "integrity_options.cut_page_checksum=false"}));
  CHECK(io.cascade_cut_seal_digest.value_or("") == "rows");
  CHECK(io.cut_page_checksum == false);
}

TEST_CASE("cut seal file: cascade hand-off under each digest kind")  // NOLINT
{
  struct Variant
  {
    std::optional<std::string> digest;
    bool seal {true};
  };
  for (const auto& v : {Variant {.digest = std::nullopt, .seal = true},
                        Variant {.digest = "file", .seal = true},
                        Variant {.digest = "rows", .seal = true},
                        Variant {.digest = "file", .seal = false}})
  {
    CAPTURE(v.digest.value_or("<default>"));
    CAPTURE(v.seal);
    const auto dir = test::unique_test_dir("cut_seal_file_cascade");
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    planning.options.output_directory = (dir / "out").string();
    planning.options.integrity_options.cascade_cut_seal = v.seal;
    if (v.digest) {
      planning.options.integrity_options.cascade_cut_seal_digest = *v.digest;
    }
    PlanningLP planning_lp(std::move(planning));
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.max_iterations = 20;
    base.convergence_tol = 1e-4;
    base.apertures = std::vector<Uid> {};
    CascadeOptions cascade;
    cascade.level_array = {
        CascadeLevel {
            .name = OptName {"level0"},
            .model_options = ModelOptions {.use_single_bus = OptBool {true}},
            .sddp_options =
                CascadeLevelMethod {
                    .max_iterations = OptInt {10},
                    .apertures = Array<Uid> {},
                },
        },
        CascadeLevel {
            .name = OptName {"level1"},
            .model_options = ModelOptions {.use_single_bus = OptBool {true}},
            .sddp_options =
                CascadeLevelMethod {
                    .max_iterations = OptInt {10},
                    .apertures = Array<Uid> {},
                },
            .transition =
                CascadeTransition {.inherit_optimality_cuts = OptInt {-1}},
        },
    };
    const gtopt::test::LogCapture logs {100'000};
    CascadePlanningMethod solver(std::move(base), std::move(cascade));
    const auto result = solver.solve(planning_lp, SolverOptions {});
    REQUIRE_MESSAGE(
        result.has_value(),
        (result ? std::string {} : std::string {result.error().message}));
    CHECK(logs.contains("serialized"));
    CHECK(logs.contains("transferred"));
    CHECK_FALSE(logs.contains("cut seal"));
  }
}

TEST_CASE(
    "cut seal file: an unknown cascade digest kind is an error")  // NOLINT
{
  {
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    planning.options.output_directory =
        (test::unique_test_dir("cut_seal_file_cascade_bad") / "out").string();
    planning.options.integrity_options.cascade_cut_seal_digest = "sha1";
    PlanningLP planning_lp(std::move(planning));
    CascadeOptions cascade;
    cascade.level_array = {CascadeLevel {.name = OptName {"only"}}};
    CascadePlanningMethod solver(gtopt::test::engine_sddp_options(),
                                 std::move(cascade));
    CHECK_THROWS_WITH_AS(
        std::ignore = solver.solve(planning_lp, SolverOptions {}),
        doctest::Contains("cascade_cut_seal_digest"),
        std::exception);
  }
}
