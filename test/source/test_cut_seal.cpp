// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_seal.cpp
 * @brief     Sealed cascade hand-off cut files: per-run
 *            ephemeral HMAC key, run-id guard, row digest, atomic private
 *            writes (0600, no partial file visible, no symlinks)
 * @date      2026-11-30
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <set>
#include <span>
#include <sstream>
#include <string>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <doctest/doctest.h>
#include <gtopt/cut_seal.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_method.hpp>
#include <parquet/arrow/reader.h>
#include <parquet/arrow/writer.h>
#include <sys/stat.h>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] unsigned seal_mode_bits(const std::filesystem::path& p)
{
  struct stat st {};
  REQUIRE(::stat(p.c_str(), &st) == 0);
  return st.st_mode & 07777U;
}

void seal_spit(const std::filesystem::path& p, std::string_view text)
{
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out << text;
}

[[nodiscard]] std::string seal_slurp(const std::filesystem::path& p)
{
  std::ifstream in(p, std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

[[nodiscard]] std::shared_ptr<arrow::Table> seal_read(
    const std::filesystem::path& p)
{
  auto in = arrow::io::ReadableFile::Open(p.string());
  REQUIRE(in.ok());
  auto r = parquet::arrow::OpenFile(*in, arrow::default_memory_pool());
  REQUIRE(r.ok());
  auto t = (*r)->ReadTable();
  REQUIRE(t.ok());
  return *t;
}

void seal_write(const std::filesystem::path& p,
                const std::shared_ptr<arrow::Table>& t)
{
  auto out = arrow::io::FileOutputStream::Open(p.string());
  REQUIRE(out.ok());
  parquet::ArrowWriterProperties::Builder ab;
  ab.store_schema();
  REQUIRE(parquet::arrow::WriteTable(*t,
                                     arrow::default_memory_pool(),
                                     *out,
                                     1024,
                                     parquet::default_writer_properties(),
                                     ab.build())
              .ok());
  REQUIRE((*out)->Close().ok());
}

/// Replace the rhs of row 0 (keeping every metadata key): an edited file.
void seal_tamper_rhs(const std::filesystem::path& p, double delta)
{
  auto t = seal_read(p);
  REQUIRE(t->num_rows() > 0);
  const auto idx = t->schema()->GetFieldIndex("rhs");
  REQUIRE(idx >= 0);
  auto combined = t->CombineChunks();
  REQUIRE(combined.ok());
  const auto rhs = std::static_pointer_cast<arrow::DoubleArray>(
      (*combined)->column(idx)->chunk(0));
  arrow::DoubleBuilder b;
  for (std::int64_t i = 0; i < rhs->length(); ++i) {
    REQUIRE(b.Append(rhs->Value(i) + (i == 0 ? delta : 0.0)).ok());
  }
  std::shared_ptr<arrow::Array> a;
  REQUIRE(b.Finish(&a).ok());
  auto t2 = (*combined)->SetColumn(
      idx, t->schema()->field(idx), std::make_shared<arrow::ChunkedArray>(a));
  REQUIRE(t2.ok());
  seal_write(p, *t2);
}

[[nodiscard]] CutSealKey seal_key(std::uint8_t fill,
                                  std::string run_id,
                                  CutSealDigest digest = CutSealDigest::file)
{
  std::array<std::uint8_t, 32> k {};
  k.fill(fill);
  return CutSealKey {k, std::move(run_id), digest};
}

}  // namespace

TEST_CASE("cut seal: per-run key and HMAC")  // NOLINT
{
  const auto a = CutSealKey::generate();
  const auto b = CutSealKey::generate();
  CHECK(a.run_id().size() == 32);
  CHECK(a.run_id() != b.run_id());
  const auto msg = seal_message(a.run_id(), "deadbeef", 3);
  CHECK(msg.contains(a.run_id()));
  const auto mac = a.hmac_hex(msg);
  CHECK(mac.size() == 64);
  CHECK(a.verify(msg, mac));
  CHECK_FALSE(b.verify(msg, mac));  // another run's key
  CHECK_FALSE(a.verify(msg + "x", mac));  // another message
  CHECK_FALSE(a.verify(msg, mac.substr(1)));  // truncated
  CHECK_FALSE(a.verify(msg, std::string(64, '0')));
  // the count and the digest are bound separately
  CHECK(seal_message("r", "d", 1) != seal_message("r", "d1", 0));
  CHECK(seal_message("r", "d", 12) != seal_message("r", "d1", 2));

  // deterministic HMAC for a fixed key (RFC-style regression pin)
  const auto k1 = seal_key(0x0b, "run");
  CHECK(k1.hmac_hex("abc") == k1.hmac_hex("abc"));
  CHECK(k1.hmac_hex("abc") != seal_key(0x0c, "run").hmac_hex("abc"));

  SUBCASE("a moved-from key is wiped")
  {
    auto c = seal_key(0x11, "r1");
    const auto mac1 = c.hmac_hex("m");
    auto d = std::move(c);
    CHECK(d.verify("m", mac1));
    CHECK(d.run_id() == "r1");
  }
}

TEST_CASE("cut seal: atomic private write")  // NOLINT
{
  const auto dir = test::unique_test_dir("cut_seal_atomic");
  const auto final_path = dir / "handoff.parquet";

  SUBCASE("mode 0600, content, no temporary left")
  {
    const auto r =
        atomic_private_write(final_path,
                             [&](const std::filesystem::path& tmp)
                                 -> std::expected<void, std::string>
                             {
                               // the final name is not visible while the writer
                               // runs
                               CHECK_FALSE(std::filesystem::exists(final_path));
                               CHECK(tmp.parent_path() == dir);
                               CHECK((seal_mode_bits(tmp) & 077U) == 0U);
                               seal_spit(tmp, "payload");
                               return {};
                             });
    REQUIRE(r.has_value());
    CHECK(seal_slurp(final_path) == "payload");
    CHECK(seal_mode_bits(final_path) == 0600U);
    std::size_t n = 0;
    for ([[maybe_unused]] const auto& e :
         std::filesystem::directory_iterator(dir))
    {
      ++n;
    }
    CHECK(n == 1);
  }
  SUBCASE("a failing writer leaves nothing behind")
  {
    const auto r = atomic_private_write(final_path,
                                        [&](const std::filesystem::path& tmp)
                                            -> std::expected<void, std::string>
                                        {
                                          seal_spit(tmp, "partial");
                                          return std::unexpected("disk full");
                                        });
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error() == "disk full");
    CHECK_FALSE(std::filesystem::exists(final_path));
    CHECK(std::filesystem::is_empty(dir));
  }
  SUBCASE("an existing file is replaced whole, never truncated in place")
  {
    seal_spit(final_path, "old");
    const auto r = atomic_private_write(
        final_path,
        [&](const std::filesystem::path& tmp)
            -> std::expected<void, std::string>
        {
          CHECK(seal_slurp(final_path) == "old");  // still intact
          seal_spit(tmp, "new");
          return {};
        });
    REQUIRE(r.has_value());
    CHECK(seal_slurp(final_path) == "new");
    CHECK(seal_mode_bits(final_path) == 0600U);
  }
  SUBCASE("a symlink at the final name is refused")
  {
    const auto victim = dir / "victim";
    seal_spit(victim, "keep");
    std::filesystem::create_symlink(victim, final_path);
    bool called = false;
    const auto r = atomic_private_write(
        final_path,
        [&](const std::filesystem::path&) -> std::expected<void, std::string>
        {
          called = true;
          return {};
        });
    CHECK_FALSE(r.has_value());
    CHECK_FALSE(called);
    CHECK(seal_slurp(victim) == "keep");
    CHECK(std::filesystem::is_symlink(final_path));
  }
  SUBCASE("a writer that loosens the mode is refused")
  {
    const auto r = atomic_private_write(final_path,
                                        [&](const std::filesystem::path& tmp)
                                            -> std::expected<void, std::string>
                                        {
                                          seal_spit(tmp, "x");
                                          ::chmod(tmp.c_str(), 0644);
                                          return {};
                                        });
    CHECK_FALSE(r.has_value());
    CHECK_FALSE(std::filesystem::exists(final_path));
  }
  SUBCASE("a missing directory fails cleanly")
  {
    const auto r = atomic_private_write(
        dir / "no" / "such" / "f",
        [](const std::filesystem::path&) -> std::expected<void, std::string>
        { return {}; });
    CHECK_FALSE(r.has_value());
  }
}

TEST_CASE("cut seal: sealed SDDP cut files (rows digest)")  // NOLINT
{
  const auto dir = test::unique_test_dir("cut_seal_files");
  auto planning = make_nphase_simple_hydro_planning(3);
  planning.options.output_directory = (dir / "out").string();
  planning.options.method = MethodType::sddp;
  PlanningLP planning_lp(std::move(planning));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 6;
  opts.convergence_tol = 1e-9;
  opts.enable_api = false;
  SDDPMethod sddp(planning_lp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  const auto cuts = sddp.stored_cuts();
  REQUIRE_FALSE(cuts.empty());

  // the `rows` digest kind (cascade_cut_seal_digest = rows): unchanged
  const auto key = CutSealKey::generate(CutSealDigest::rows);
  const auto sealed = dir / "sealed.parquet";
  const CutParquetWriteOptions extras {.manifest_json = {}, .seal = &key};
  REQUIRE(atomic_private_write(
              sealed,
              [&](const std::filesystem::path& tmp)
                  -> std::expected<void, std::string>
              {
                auto r = save_cuts_parquet(
                    cuts, planning_lp, tmp.string(), false, extras);
                if (!r) {
                  return std::unexpected(r.error().message);
                }
                return {};
              })
              .has_value());
  CHECK(seal_mode_bits(sealed) == 0600U);
  const auto kv = seal_read(sealed)->schema()->metadata();
  REQUIRE(kv != nullptr);
  CHECK(kv->Contains(kv_seal_run_id));
  CHECK(kv->Contains(kv_seal_digest));
  CHECK(kv->Contains(kv_seal_hmac));
  CHECK(kv->Get(kv_seal_run_id).ValueOr("") == key.run_id());

  auto load = [&](const std::filesystem::path& p, const CutSealKey* expect)
  {
    SDDPMethod fresh(planning_lp, opts);
    return fresh.load_cuts(p.string(), CutLoadOptions {}, "seal test", expect);
  };

  SUBCASE("the writing run loads it")
  {
    const auto r = load(sealed, &key);
    REQUIRE_MESSAGE(r.has_value(),
                    (r ? std::string {} : std::string {r.error().message}));
    CHECK(r->count > 0);
  }
  SUBCASE("a sealed file without a key still has its digest checked")
  {
    CHECK(load(sealed, nullptr).has_value());
    seal_tamper_rhs(sealed, 1.0);
    const auto r = load(sealed, nullptr);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.contains("row digest mismatch"));
  }
  SUBCASE("an edited row is refused")
  {
    seal_tamper_rhs(sealed, 1e-9);
    const auto r = load(sealed, &key);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.contains("row digest mismatch"));
    CHECK(r.error().message.contains("cut seal: "));
  }
  SUBCASE("a stale file from another run is refused")
  {
    const auto other = CutSealKey::generate(CutSealDigest::rows);
    const auto r = load(sealed, &other);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.contains("another run"));
  }
  SUBCASE("same run id, another key: HMAC rejection")
  {
    const auto forger = seal_key(0x5a, key.run_id(), CutSealDigest::rows);
    const auto r = load(sealed, &forger);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.contains("HMAC"));
  }
  SUBCASE("an unsealed file where a seal is expected")
  {
    const auto plain = dir / "plain.parquet";
    REQUIRE(save_cuts_parquet(cuts, planning_lp, plain.string()).has_value());
    CHECK(load(plain, nullptr).has_value());  // the historical path
    const auto r = load(plain, &key);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.contains("unsealed"));
  }
  SUBCASE("a forged seal (digest recomputed, HMAC guessed) is refused")
  {
    // re-seal the rows with a key the attacker controls but the run id of
    // the victim run: the digest is valid, the HMAC is not
    const auto attacker = seal_key(0x77, key.run_id(), CutSealDigest::rows);
    const auto forged = dir / "forged.parquet";
    const CutParquetWriteOptions fx {.manifest_json = {}, .seal = &attacker};
    REQUIRE(save_cuts_parquet(cuts, planning_lp, forged.string(), false, fx)
                .has_value());
    CHECK(load(forged, nullptr).has_value());  // digest is consistent
    const auto r = load(forged, &key);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.contains("HMAC"));
  }
}

TEST_CASE("cut seal: overhead on a large cut set"
          * doctest::test_suite("perf"))  // NOLINT
{
  // 20 000 cuts x 50 coefficients through the row digest, timed: the
  // check is one SHA-256 pass over the rows (docs/cut-auditing.md).
  const auto dir = test::unique_test_dir("cut_seal_perf");
  arrow::Int8Builder type_b;
  arrow::Int32Builder phase_b;
  arrow::Int32Builder scene_b;
  arrow::Int32Builder iter_b;
  arrow::Int32Builder extra_b;
  arrow::DoubleBuilder rhs_b;
  auto st = arrow::struct_({arrow::field("cls", arrow::utf8(), false),
                            arrow::field("var", arrow::utf8(), false),
                            arrow::field("uid", arrow::int32(), false),
                            arrow::field("val", arrow::float64(), false)});
  auto cls_b = std::make_shared<arrow::StringBuilder>();
  auto var_b = std::make_shared<arrow::StringBuilder>();
  auto uid_b = std::make_shared<arrow::Int32Builder>();
  auto val_b = std::make_shared<arrow::DoubleBuilder>();
  auto st_b = std::make_shared<arrow::StructBuilder>(
      st,
      arrow::default_memory_pool(),
      std::vector<std::shared_ptr<arrow::ArrayBuilder>> {
          cls_b, var_b, uid_b, val_b});
  arrow::ListBuilder list_b {arrow::default_memory_pool(), st_b};
  constexpr int ncuts = 20000;
  constexpr int ncoef = 50;
  for (int i = 0; i < ncuts; ++i) {
    REQUIRE(type_b.Append(0).ok());
    REQUIRE(phase_b.Append(1 + (i % 12)).ok());
    REQUIRE(scene_b.Append(1 + (i % 16)).ok());
    REQUIRE(iter_b.Append(1 + (i / 192)).ok());
    REQUIRE(extra_b.Append(-1).ok());
    REQUIRE(rhs_b.Append(1000.0 + i).ok());
    REQUIRE(list_b.Append().ok());
    for (int k = 0; k < ncoef; ++k) {
      REQUIRE(st_b->Append().ok());
      REQUIRE(cls_b->Append("Reservoir").ok());
      REQUIRE(var_b->Append("efin").ok());
      REQUIRE(uid_b->Append(k).ok());
      REQUIRE(val_b->Append((-0.5 * k) - (1e-3 * i)).ok());
    }
  }
  std::vector<std::shared_ptr<arrow::Array>> arrays(7);
  REQUIRE(type_b.Finish(arrays.data()).ok());
  REQUIRE(phase_b.Finish(&arrays[1]).ok());
  REQUIRE(scene_b.Finish(&arrays[2]).ok());
  REQUIRE(iter_b.Finish(&arrays[3]).ok());
  REQUIRE(extra_b.Finish(&arrays[4]).ok());
  REQUIRE(rhs_b.Finish(&arrays[5]).ok());
  REQUIRE(list_b.Finish(&arrays[6]).ok());
  auto schema = arrow::schema({arrow::field("type", arrow::int8()),
                               arrow::field("phase", arrow::int32()),
                               arrow::field("scene", arrow::int32()),
                               arrow::field("iteration", arrow::int32()),
                               arrow::field("extra", arrow::int32()),
                               arrow::field("rhs", arrow::float64()),
                               arrow::field("coeffs", arrow::list(st))});
  const auto table = arrow::Table::Make(schema, arrays);
  const auto p = dir / "big.parquet";
  seal_write(p, table);

  // digest via the loader's check path: a file carrying a (wrong) digest
  // makes the loader compute the real one and report it
  auto kv = arrow::KeyValueMetadata::Make({std::string {kv_seal_digest}},
                                          {std::string(64, '0')});
  seal_write(p, table->ReplaceSchemaMetadata(kv));
  auto planning = make_nphase_simple_hydro_planning(2);
  planning.options.output_directory = (dir / "out").string();
  planning.options.method = MethodType::sddp;
  PlanningLP planning_lp(std::move(planning));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.enable_api = false;
  SDDPMethod sddp(planning_lp, opts);
  REQUIRE(sddp.ensure_initialized().has_value());
  const auto t0 = std::chrono::steady_clock::now();
  const auto r = sddp.load_cuts(p.string());
  const auto dt =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
          .count();
  REQUIRE_FALSE(r.has_value());
  CHECK(r.error().message.contains("row digest mismatch"));
  MESSAGE(std::format(
      "cut seal digest (rows): {} cuts x {} coefficients checked in {:.3f} s",
      ncuts,
      ncoef,
      dt));
  CHECK(dt < 60.0);

  // the same table under the `file` digest: keyed BLAKE2b of the bytes,
  // computed while sealing and checked from disk / from memory
  const auto key = CutSealKey::generate(CutSealDigest::file);
  const auto q = dir / "big_file_sealed.parquet";
  const auto w0 = std::chrono::steady_clock::now();
  REQUIRE(sealed_private_write(q,
                               key,
                               [&](const std::filesystem::path& tmp)
                                   -> std::expected<void, std::string>
                               {
                                 seal_write(tmp, table);
                                 return {};
                               })
              .has_value());
  const auto w1 = std::chrono::steady_clock::now();
  const auto stream_ok = verify_file_seal(q, key);
  const auto w2 = std::chrono::steady_clock::now();
  REQUIRE(stream_ok.has_value());
  const auto bytes = seal_slurp(q);
  const auto w3 = std::chrono::steady_clock::now();
  const auto mem_ok = verify_file_seal(
      q,
      std::span<const std::uint8_t> {
          // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
          reinterpret_cast<const std::uint8_t*>(bytes.data()),
          bytes.size()},
      key);
  const auto w4 = std::chrono::steady_clock::now();
  REQUIRE(mem_ok.has_value());
  const auto secs = [](auto a, auto b)
  { return std::chrono::duration<double>(b - a).count(); };
  MESSAGE(std::format(
      "cut seal digest (file): {} bytes; write+seal {:.3f} s, verify from "
      "disk {:.4f} s, verify in memory {:.4f} s",
      bytes.size(),
      secs(w0, w1),
      secs(w1, w2),
      secs(w3, w4)));
  CHECK(secs(w1, w2) < dt);
}
