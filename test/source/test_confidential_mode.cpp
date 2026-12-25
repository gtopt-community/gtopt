// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_confidential_mode.cpp
 * @brief     Sealed reserve-market inputs and confidential market mode,
 *            end to end through gtopt_main
 * @date      2026-12-02
 *
 * The tiny 3-bus reserve market (test_reserve_market.cpp) with its offer
 * table sealed (Parquet) and the operator δ in a sealed planning file.
 * Sentinels: the offer price 987654.321 (above its cap, so removed and
 * without effect on the LP) and δ = 123456.789 (every group is pivotal,
 * so δ does not move a cap).  Neither may appear in any file or log.
 */

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <arrow/io/compressed.h>
#include <arrow/util/compression.h>
#include <doctest/doctest.h>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/minisign.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/pricing_mode.hpp>
#include <gtopt/sealed_file.hpp>
#include <gtopt/solver_status_document.hpp>
#include <parquet/arrow/writer.h>
#include <sodium.h>
#include <spdlog/spdlog.h>

#include "log_capture.hpp"
#include "solver_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

#ifndef _WIN32
#  include <sys/resource.h>
#  include <sys/stat.h>
#  ifdef __linux__
#    include <sys/prctl.h>
#  endif
#endif

using namespace gtopt;
namespace fs = std::filesystem;

namespace
{

constexpr std::string_view conf_price_sentinel = "987654.321";
constexpr std::string_view conf_delta_sentinel = "123456.789";

/// g1's energy cost in the inference test: 60 MW at it makes the
/// objective a distinctive number (no counter or timing equals it).
constexpr double conf_infer_g1_cost = 10.271828;

/// @p g1_gcost: g1's energy cost (10 in the reference case); a
/// distinctive value makes the objective a distinctive number.
[[nodiscard]] std::string conf_case_json(std::string_view offers,
                                         double g1_gcost = 10.0)
{
  const auto solver = solver_test::first_mip_solver();
  return std::format(R"({{
  "options": {{"annual_discount_rate": 0.0,
    "output_format": "csv", "output_compression": "uncompressed",
    "input_format": "parquet",
    "lp_matrix_options": {{"solver_name": "{}"}},
    "model_options": {{"demand_fail_cost": 1000, "scale_objective": 1,
                      "use_kirchhoff": true}},
    "reserve_market_options": {{"settlement": true}}}},
  "simulation": {{"block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1}}]}},
  "system": {{"name": "rm_conf",
    "bus_array": [{{"uid": 1, "name": "b1"}}, {{"uid": 2, "name": "b2"}},
                  {{"uid": 3, "name": "b3"}}],
    "line_array": [
      {{"uid": 1, "name": "l12", "bus_a": "b1", "bus_b": "b2",
       "reactance": 0.1, "tmax_ab": 500, "tmax_ba": 500}},
      {{"uid": 2, "name": "l23", "bus_a": "b2", "bus_b": "b3",
       "reactance": 0.1, "tmax_ab": 500, "tmax_ba": 500}},
      {{"uid": 3, "name": "l13", "bus_a": "b1", "bus_b": "b3",
       "reactance": 0.1, "tmax_ab": 500, "tmax_ba": 500}}],
    "demand_array": [{{"uid": 1, "name": "d3", "bus": "b3", "capacity": 60}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", "gcost": {}, "pmax": 100,
       "capacity": 100}},
      {{"uid": 2, "name": "g2", "bus": "b2", "gcost": 20, "pmax": 100,
       "capacity": 100}},
      {{"uid": 3, "name": "g3", "bus": "b3", "gcost": 25, "pmax": 50,
       "capacity": 50}}],
    "commitment_array": [{{"uid": 1, "name": "uc_g3", "generator": "g3",
                          "pmin": 10}}],
    "reserve_zone_array": [{{"uid": 1, "name": "z1", "urreq": 40,
                            "drreq": 10, "urcost": 1000, "drcost": 1000}}],
    "reserve_provision_array": [
      {{"uid": 1, "name": "rp1", "generator": "g1", "reserve_zones": [1],
       "urmax": 100, "drmax": 100, "ur_provision_factor": 1,
       "dr_provision_factor": 1}},
      {{"uid": 2, "name": "rp2", "generator": "g2", "reserve_zones": [1],
       "urmax": 100, "drmax": 100, "ur_provision_factor": 1,
       "dr_provision_factor": 1}},
      {{"uid": 3, "name": "rp3", "generator": "g3", "reserve_zones": [1],
       "urmax": 50, "ur_provision_factor": 1}}],
    "reserve_market_array": [{{"uid": 1, "name": "sscc",
      "service_array": [
        {{"name": "R+", "reserve_zone": "z1", "direction": "up"}},
        {{"name": "R-", "reserve_zone": "z1", "direction": "dn",
         "gamma": 0.5}}],
      "participant_array": [{{"name": "p1", "group": "G1"}},
                            {{"name": "p2", "group": "G3"}},
                            {{"name": "p3", "group": "G2"}}],
      "configuration_array": [
        {{"name": "c1", "participant": "p1", "generator": "g1",
         "technology": "ccgt"}},
        {{"name": "c2", "participant": "p2", "generator": "g2",
         "technology": "ocgt"}},
        {{"name": "c3", "participant": "p3", "generator": "g3",
         "technology": "ccgt"}}],
      "capacity_array": [
        {{"configuration": "c1", "service": "R+", "max_mw": 20}},
        {{"configuration": "c1", "service": "R-", "max_mw": 10}},
        {{"configuration": "c3", "service": "R+", "max_mw": 30}}],
      "theta_array": [
        {{"technology": "ccgt", "service": "R+", "theta": 4}},
        {{"technology": "ccgt", "service": "R-", "theta": 6}},
        {{"technology": "ocgt", "service": "R+", "theta": 50}},
        {{"technology": "ocgt", "service": "R-", "theta": 50}}],
      {}}}]
  }}
}})",
                     solver,
                     g1_gcost,
                     offers);
}

[[nodiscard]] std::string conf_delta_json()
{
  return std::format(
      R"({{"options": {{"reserve_market_options": {{"delta_array": [
      {{"service": "R+", "block": "ALL", "delta": {}}}]}}}}}})",
      conf_delta_sentinel);
}

void conf_write(const fs::path& p, std::string_view text)
{
  std::ofstream f(p, std::ios::binary | std::ios::trunc);
  f << text;
}

/// Write @p text zstd-compressed (a committed `.csv.zst`).
void conf_write_zst(const fs::path& p, std::string_view text)
{
  auto file = arrow::io::FileOutputStream::Open(p.string());
  REQUIRE(file.ok());
  auto codec = arrow::util::Codec::Create(arrow::Compression::ZSTD);
  REQUIRE(codec.ok());
  auto out = arrow::io::CompressedOutputStream::Make(codec->get(), *file);
  REQUIRE(out.ok());
  REQUIRE((*out)->Write(text.data(), static_cast<int64_t>(text.size())).ok());
  REQUIRE((*out)->Close().ok());
}

[[nodiscard]] std::string conf_read(const fs::path& p)
{
  std::ifstream f(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

/// @p name with its per_phase shard tag `_s0_p0.` replaced by the
/// per_scene `_s0.` (unchanged when it has none).
[[nodiscard]] std::string conf_per_scene_name(std::string_view name)
{
  std::string out {name};
  constexpr std::string_view tag {"_s0_p0."};
  if (const auto pos = out.find(tag); pos != std::string::npos) {
    out.replace(pos, tag.size(), "_s0.");
  }
  return out;
}

/// The result-stream file @p name (spelled with the per_phase `_s0_p0`
/// shard tag) as written under @p dir in either `output_partition`
/// layout: @p name when it (or its `.gtseal`) exists, else the per_scene
/// `_s0` spelling.
[[nodiscard]] std::string conf_shard(const fs::path& dir, std::string_view name)
{
  std::string per_phase {name};
  if (fs::exists(dir / per_phase) || fs::exists(dir / (per_phase + ".gtseal")))
  {
    return per_phase;
  }
  return conf_per_scene_name(name);
}

/// True when @p name exists under @p dir in either layout.
[[nodiscard]] bool conf_any_shard_exists(const fs::path& dir,
                                         std::string_view name)
{
  return fs::exists(dir / std::string {name})
      || fs::exists(dir / conf_per_scene_name(name));
}

/// The offer table as Parquet bytes (price of c1/R- = the sentinel).
[[nodiscard]] std::string conf_offers_parquet()
{
  arrow::StringBuilder cfg;
  arrow::StringBuilder svc;
  arrow::StringBuilder blk;
  arrow::DoubleBuilder price;
  const auto add = [&](const char* c, const char* s, double p)
  {
    REQUIRE(cfg.Append(c).ok());
    REQUIRE(svc.Append(s).ok());
    REQUIRE(blk.Append("ALL").ok());
    REQUIRE(price.Append(p).ok());
  };
  add("c1", "R+", 2.0);
  add("c1", "R-", 987654.321);
  add("c3", "R+", 1.0);
  std::shared_ptr<arrow::Array> a1;
  std::shared_ptr<arrow::Array> a2;
  std::shared_ptr<arrow::Array> a3;
  std::shared_ptr<arrow::Array> a4;
  REQUIRE(cfg.Finish(&a1).ok());
  REQUIRE(svc.Finish(&a2).ok());
  REQUIRE(blk.Finish(&a3).ok());
  REQUIRE(price.Finish(&a4).ok());
  const auto table = arrow::Table::Make(
      arrow::schema({arrow::field("configuration", arrow::utf8()),
                     arrow::field("service", arrow::utf8()),
                     arrow::field("block", arrow::utf8()),
                     arrow::field("price", arrow::float64())}),
      {a1, a2, a3, a4});
  auto sink = arrow::io::BufferOutputStream::Create();
  REQUIRE(sink.ok());
  REQUIRE(parquet::arrow::WriteTable(
              *table, arrow::default_memory_pool(), *sink, 1024)
              .ok());
  auto buf = (*sink)->Finish();
  REQUIRE(buf.ok());
  return (*buf)->ToString();
}

[[nodiscard]] std::vector<unsigned char> conf_bytes(std::string_view s)
{
  return {s.begin(), s.end()};
}

/// A fresh minisign (Ed25519) signing key, as `minisign -G` would make.
[[nodiscard]] MinisignSecretKey conf_signer()
{
  MinisignSecretKey k;
  std::array<unsigned char, crypto_sign_PUBLICKEYBYTES> pk {};
  REQUIRE(::crypto_sign_keypair(pk.data(), k.secret_key.data()) == 0);
  ::randombytes_buf(k.key_id.data(), k.key_id.size());
  return k;
}

/// `<p>.minisig` of the file @p p, signed by @p key.
void conf_sign(const fs::path& p, const MinisignSecretKey& key)
{
  const auto sig = sign_minisign(conf_read(p), key, "file:sealed input");
  REQUIRE(sig.has_value());
  auto sp = p;
  sp += ".minisig";
  conf_write(sp, *sig);
}

/// One case directory: plaintext and sealed variants of the same inputs.
/// Every sealed file is signed by the bidder key `signer`, whose public
/// key is the allow-list `signers/`.
struct ConfCase
{
  fs::path dir;
  fs::path key;
  fs::path pub;
  seal::PublicKey pk {};
  MinisignSecretKey signer {conf_signer()};
  fs::path signers;

  explicit ConfCase(std::string_view tag, double g1_gcost = 10.0)
      : dir(test::unique_test_dir(tag))
      , signers(dir / "signers")
  {
    fs::create_directories(signers);
    conf_write(signers / "bidder.pub", signer.public_key_text());
#ifndef _WIN32
    ::chmod(signers.c_str(), 0700);
    ::chmod((signers / "bidder.pub").c_str(), 0644);
#endif
    const auto sk = seal::SecretKey::generate();
    pk = sk.public_key();
    key = dir / "operator.key";
    conf_write(key, seal::format_secret_key(sk));
#ifndef _WIN32
    ::chmod(key.c_str(), 0600);
#endif
    pub = dir / "operator.pub";
    conf_write(pub, seal::format_public_key(pk));
    fs::create_directories(dir / "plain" / "ReserveMarket");
    fs::create_directories(dir / "sealed" / "ReserveMarket");
    const auto json = conf_case_json(R"("offer_table": "offers")", g1_gcost);
    for (const auto* sub : {"plain", "sealed"}) {
      conf_write(dir / sub / "case.json", json);
    }
    const auto offers = conf_offers_parquet();
    conf_write(dir / "plain" / "ReserveMarket" / "offers.parquet", offers);
    conf_write(dir / "plain" / "delta.json", conf_delta_json());
    seal_to(dir / "sealed" / "ReserveMarket" / "offers.parquet.gtseal",
            offers,
            "table:ReserveMarket/offers.parquet");
    seal_to(dir / "sealed" / "delta.json.gtseal",
            conf_delta_json(),
            "planning:delta.json");
  }

  void seal_to(const fs::path& p,
               std::string_view plain,
               std::string_view role) const
  {
    const std::vector<seal::PublicKey> to {pk};
    const auto sealed = seal::seal(conf_bytes(plain), role, to);
    REQUIRE(sealed.has_value());
    conf_write(
        p,
        std::string_view {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
            reinterpret_cast<const char*>(sealed->data()),
            sealed->size()});
    conf_sign(p, signer);
  }

  [[nodiscard]] MainOptions opts(std::string_view sub,
                                 const fs::path& out,
                                 std::vector<std::string> extra = {}) const
  {
    const auto base = dir / sub;
    MainOptions o {
        .planning_files =
            {(base / "case.json").string(),
             (base / (sub == "sealed" ? "delta.json.gtseal" : "delta.json"))
                 .string()},
        .set_options = {"input_directory=" + base.string(),
                        "output_directory=" + out.string(),
                        "log_directory=" + (out / "logs").string()},
    };
    if (sub == "sealed") {
      o.decrypt_key_file = key.string();
      o.bidder_keys_dir = signers.string();
    }
    for (auto& e : extra) {
      o.set_options.push_back(std::move(e));
    }
    return o;
  }
};

/// Every regular file under @p root (recursive).
[[nodiscard]] std::vector<fs::path> conf_files(const fs::path& root)
{
  std::vector<fs::path> out;
  if (!fs::exists(root)) {
    return out;
  }
  for (const auto& e : fs::recursive_directory_iterator(root)) {
    if (e.is_regular_file()) {
      out.push_back(e.path());
    }
  }
  return out;
}

/// Files under @p root whose content holds a sentinel.
[[nodiscard]] std::vector<std::string> conf_leaks(const fs::path& root)
{
  std::vector<std::string> bad;
  for (const auto& f : conf_files(root)) {
    const auto text = conf_read(f);
    if (text.contains(conf_price_sentinel) || text.contains("987654.32")
        || text.contains(conf_delta_sentinel) || text.contains("123456.79"))
    {
      bad.push_back(f.string());
    }
  }
  return bad;
}

/// Files under the temp directory @p tmp that hold a sentinel, outside
/// the test's own case directories (`gtopt_conf_*`: the plaintext inputs
/// and the clear runs of every confidential-mode case live there and
/// carry the sentinels on purpose).  What remains is what gtopt itself
/// may have left in the temp directory.
[[nodiscard]] std::vector<std::string> conf_tmp_leaks(const fs::path& tmp)
{
  std::vector<std::string> bad;
  if (!fs::exists(tmp)) {
    return bad;
  }
  for (const auto& e : fs::directory_iterator(tmp)) {
    if (e.path().filename().string().starts_with("gtopt_conf_")) {
      continue;
    }
    if (e.is_directory()) {
      auto sub = conf_leaks(e.path());
      bad.insert(bad.end(), sub.begin(), sub.end());
    } else if (e.is_regular_file()) {
      const auto text = conf_read(e.path());
      if (text.contains(conf_price_sentinel) || text.contains("987654.32")
          || text.contains(conf_delta_sentinel) || text.contains("123456.79"))
      {
        bad.push_back(e.path().string());
      }
    }
  }
  return bad;
}

[[nodiscard]] bool conf_is_model_file(const fs::path& f)
{
  const auto n = f.filename().string();
  return n.ends_with(".lp") || n.ends_with(".mps") || n.ends_with(".lp.gz")
      || n.ends_with(".lp.zst") || n.ends_with(".mps.gz")
      || n.ends_with(".mps.zst") || n.ends_with(".ilp") || n == "core"
      || n.starts_with("core.") || n.ends_with(".iis")
      || n.contains("solver_log") || n.ends_with(".clp");
}

[[nodiscard]] bool conf_has_model_file(const fs::path& root)
{
  return std::ranges::any_of(conf_files(root), conf_is_model_file);
}

/// Model files under @p root (sorted), to tell the ones a run created
/// from those other tests of the same process left in a shared root.
[[nodiscard]] std::vector<fs::path> conf_model_files(const fs::path& root)
{
  auto files = conf_files(root);
  std::erase_if(files,
                [](const fs::path& f) { return !conf_is_model_file(f); });
  std::ranges::sort(files);
  return files;
}

/// Run gtopt_main under a log capture at info level; returns the result
/// and the captured log lines.
struct ConfRun
{
  std::expected<int, std::string> result;
  std::vector<std::string> log;
};

/// Synchronous logging: with `log_directory` set, gtopt_main installs an
/// async default logger that COPIES the capture's ring-buffer sink; the
/// capture's destructor then rewrote that async logger's sink vector in
/// place while its backend thread was still draining queued messages
/// into the sink, and dropped the last reference to the ring buffer
/// (ASan: heap-use-after-free in `ringbuffer_sink::sink_it_` from
/// `thread_pool::process_next_msg_`, freed by `~LogCapture`; a SIGSEGV
/// without ASan).  Sync logging also makes the captured log complete
/// when gtopt_main returns, so the "no value in any log line" checks see
/// every line.
[[nodiscard]] ConfRun conf_run(const MainOptions& o)
{
  const test::LogCapture capture(4096);
  spdlog::default_logger()->set_level(spdlog::level::info);
  auto sync = o;
  sync.async_logger = false;
  auto r = gtopt_main(sync);
  // Whatever gtopt_main left as the default logger, the capture's
  // destructor must only ever touch a synchronous one.
  switch_to_sync_default_logger();
  return {.result = std::move(r), .log = capture.messages()};
}

[[nodiscard]] bool conf_log_has(const std::vector<std::string>& log,
                                std::string_view what)
{
  return std::ranges::any_of(log,
                             [&](const auto& l) { return l.contains(what); });
}

/// The confidential run's public summary is the plaintext one without
/// `offered_mw`; the offered MW is in the sealed `sscc_offered_mw` table,
/// row for row equal to the plaintext summary's column.
void conf_check_offered_mw(const fs::path& out_plain,
                           const fs::path& out_conf,
                           const fs::path& key)
{
  constexpr std::string_view summary = "ReserveMarket/sscc_public_summary.csv";
  constexpr std::string_view offered = "ReserveMarket/sscc_offered_mw.csv";
  const auto plain =
      read_csv_strings(conf_read(out_plain / summary)).value_or(CsvStrings {});
  const auto conf =
      read_csv_strings(conf_read(out_conf / summary)).value_or(CsvStrings {});
  REQUIRE(plain.column("offered_mw").has_value());
  REQUIRE_FALSE(plain.rows.empty());
  CHECK_FALSE(conf.column("offered_mw").has_value());
  CHECK(conf.header.size() + 1 == plain.header.size());
  REQUIRE(conf.rows.size() == plain.rows.size());
  for (std::size_t r = 0; r < plain.rows.size(); ++r) {
    for (const auto& col : conf.header) {
      CHECK(conf.at(r, col) == plain.at(r, col));
    }
  }
  // No plaintext offered-MW table in either run (the plaintext run keeps
  // the column in its summary).
  CHECK_FALSE(fs::exists(out_plain / offered));
  CHECK_FALSE(fs::exists(out_conf / offered));
  const auto sealed = out_conf / (std::string {offered} + ".gtseal");
  REQUIRE(fs::exists(sealed));
  const auto sk = seal::load_secret_key_file(key);
  REQUIRE(sk.has_value());
  const auto opened = seal::open(
      conf_bytes(conf_read(sealed)), std::format("output:{}", offered), *sk);
  REQUIRE(opened.has_value());
  const auto q = read_csv_strings((*opened)->view()).value_or(CsvStrings {});
  REQUIRE(q.rows.size() == plain.rows.size());
  for (std::size_t r = 0; r < plain.rows.size(); ++r) {
    for (const auto* col : {"day", "service", "block", "offered_mw"}) {
      CHECK(q.at(r, col) == plain.at(r, col));
    }
  }
}

/// One decimal number written in a text: a maximal run that
/// `std::from_chars` reads as a double, with no letter, digit or '.' on
/// either side.  Digits inside a hex digest, a UUID or a version string
/// ("a604f", "1.2.3") are not numbers, so a short value cannot be found
/// there by chance.
struct NumberToken
{
  std::string_view text;
  double value {};
};

[[nodiscard]] constexpr bool conf_word_char(char ch) noexcept
{
  return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z')
      || (ch >= 'A' && ch <= 'Z') || ch == '.';
}

[[nodiscard]] std::vector<NumberToken> conf_number_tokens(std::string_view text)
{
  std::vector<NumberToken> out;
  std::size_t i = 0;
  while (i < text.size()) {
    const char ch = text[i];
    const bool starts = (ch >= '0' && ch <= '9')
        || (ch == '.' && i + 1 < text.size() && text[i + 1] >= '0'
            && text[i + 1] <= '9');
    if (!starts || (i > 0 && conf_word_char(text[i - 1]))) {
      ++i;
      continue;
    }
    double value {};
    const auto* first = text.data() + i;
    const auto* last = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(first, last, value);
    const auto len = static_cast<std::size_t>(ptr - first);
    if (ec != std::errc {} || len == 0) {
      ++i;
      continue;
    }
    const std::size_t end = i + len;
    if (end >= text.size() || !conf_word_char(text[end])) {
      out.push_back({.text = text.substr(i, len), .value = value});
    }
    i = end;
  }
  return out;
}

/// True when a number written in @p text equals @p value (relative
/// tolerance @p rel_tol): the value in any formatting ("604", "604.0",
/// "6.04e+02"), never a digit run inside another token.
[[nodiscard]] bool conf_holds_number(std::string_view text,
                                     double value,
                                     double rel_tol = 1e-9)
{
  const double tol = rel_tol * std::max(1.0, std::abs(value));
  return std::ranges::any_of(conf_number_tokens(text),
                             [&](const NumberToken& t)
                             { return std::abs(t.value - value) <= tol; });
}

/// True when a number written in @p text has the significant digits
/// @p prefix as its leading digits (sign, '.' and leading zeros ignored):
/// "493827" matches 493827.1605 and 4938271.605, not "a493827f".
[[nodiscard]] bool conf_holds_digit_prefix(std::string_view text,
                                           std::string_view prefix)
{
  return std::ranges::any_of(
      conf_number_tokens(text),
      [&](const NumberToken& t)
      {
        std::string digits;
        for (const char ch : t.text) {
          if (ch == 'e' || ch == 'E') {
            break;
          }
          if (ch >= '0' && ch <= '9' && (ch != '0' || !digits.empty())) {
            digits.push_back(ch);
          }
        }
        return digits.starts_with(prefix);
      });
}

}  // namespace

TEST_CASE("confidential mode: sealed book gives the plaintext public results")
// NOLINT
{
  const ConfCase c("conf_e2e");
  const auto out_plain = c.dir / "out_plain";
  const auto out_sealed = c.dir / "out_sealed";

  const auto plain = conf_run(c.opts("plain", out_plain));
  REQUIRE(plain.result.has_value());
  CHECK_FALSE(confidential_mode_active());

  const auto tmp_models_before = conf_model_files(fs::temp_directory_path());
  const auto sealed = conf_run(c.opts("sealed", out_sealed));
  if (!sealed.result) {
    MESSAGE(sealed.result.error());
  }
  REQUIRE(sealed.result.has_value());
  CHECK(confidential_mode_active());
  CHECK(conf_log_has(sealed.log, "confidential market mode"));

#ifndef _WIN32
  SUBCASE("core dumps are off while the mode is on")
  {
    rlimit rl {};
    REQUIRE(::getrlimit(RLIMIT_CORE, &rl) == 0);
    CHECK(rl.rlim_cur == 0);
#  ifdef __linux__
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): C API
    CHECK(::prctl(PR_GET_DUMPABLE, 0, 0, 0, 0) == 0);
#  endif
  }
#endif

  SUBCASE("public outputs are identical")
  {
    for (const auto* raw : {"ReserveMarket/requirement_sol_s0_p0.csv",
                            "ReserveMarket/bidder_mw_sol_s0_p0.csv",
                            "Bus/balance_dual_s0_p0.csv"})
    {
      const auto name = conf_shard(out_plain, raw);
      INFO(name);
      REQUIRE(fs::exists(out_plain / name));
      REQUIRE(fs::exists(out_sealed / name));
      CHECK(conf_read(out_plain / name) == conf_read(out_sealed / name));
    }
  }

  SUBCASE("solver_status.json: private mode, no objective value")
  {
    const auto status = out_sealed / "solver_status.json";
    if (fs::exists(status)) {
#ifndef _WIN32
      CHECK((fs::status(status).permissions() & fs::perms::all)
            == (fs::perms::owner_read | fs::perms::owner_write));
#endif
      const auto text = conf_read(status);
      CHECK(text.find("\"lower_bound\"") == std::string::npos);
      CHECK(text.find("\"upper_bound\"") == std::string::npos);
    }
    // While the mode is on the serialiser drops every bound.
    const SolverStatusDocument doc {
        .status = "running",
        .lower_bound = 1.5,
        .upper_bound = 2.5,
        .gap = 0.4,
    };
    const auto json = solver_status_to_json(doc);
    CHECK(json.find("\"running\"") != std::string::npos);
    CHECK(json.find("\"lower_bound\"") == std::string::npos);
    CHECK(json.find("\"upper_bound\"") == std::string::npos);
    CHECK(json.find("\"gap\"") == std::string::npos);
  }

  SUBCASE("offered MW: out of the public summary, sealed like a price")
  {
    conf_check_offered_mw(out_plain, out_sealed, c.key);
  }

  SUBCASE("price-derived outputs are sealed, with the plaintext content")
  {
    const auto sk = seal::load_secret_key_file(c.key);
    REQUIRE(sk.has_value());
    for (const auto* raw : {"ReserveMarket/clearing_price_sol_s0_p0.csv",
                            "ReserveMarket/payment_total_sol_s0_p0.csv",
                            "ReserveZone/urequirement_dual_s0_p0.csv",
                            "ReserveZone/drequirement_dual_s0_p0.csv"})
    {
      const auto name = conf_shard(out_plain, raw);
      INFO(name);
      REQUIRE(fs::exists(out_plain / name));
      CHECK_FALSE(conf_any_shard_exists(out_sealed, raw));
      const auto sealed_name = name + ".gtseal";
      REQUIRE(fs::exists(out_sealed / sealed_name));
      const auto opened =
          seal::open(conf_bytes(conf_read(out_sealed / sealed_name)),
                     std::format("output:{}", name),
                     *sk);
      REQUIRE(opened.has_value());
      CHECK(std::string {(*opened)->view()} == conf_read(out_plain / name));
    }
    // Every reduced cost and every dual but the bus / line ones.
    for (const auto& f : conf_files(out_sealed)) {
      const auto n = f.filename().string();
      if ((n.contains("_cost_s") || n.contains("_dual_s"))
          && !n.ends_with(".gtseal"))
      {
        const auto cls = f.parent_path().filename().string();
        INFO(f.string());
        CHECK((cls == "Bus" || cls == "Line"));
      }
    }
  }

  SUBCASE("solution.csv: no objective in confidential mode, full copy sealed")
  {
    const auto pub = read_csv_strings(conf_read(out_sealed / "solution.csv"));
    REQUIRE(pub.has_value());
    const auto csv = pub.value_or(CsvStrings {});
    const auto i_obj = csv.column("obj_value");
    REQUIRE(i_obj.has_value());
    REQUIRE_FALSE(csv.rows.empty());
    CHECK(csv.rows.front().at(i_obj.value_or(0)).empty());
    const auto sk = seal::load_secret_key_file(c.key);
    REQUIRE(sk.has_value());
    const auto full = seal::open(
        conf_bytes(conf_read(out_sealed / "solution_full.csv.gtseal")),
        "output:solution_full.csv",
        *sk);
    REQUIRE(full.has_value());
    const auto fcsv = read_csv_strings((*full)->view()).value_or(CsvStrings {});
    const auto plain_csv =
        read_csv_strings(conf_read(out_plain / "solution.csv"))
            .value_or(CsvStrings {});
    REQUIRE_FALSE(fcsv.rows.empty());
    REQUIRE_FALSE(plain_csv.rows.empty());
    const auto i_full = fcsv.column("obj_value").value_or(0);
    const auto i_plain = plain_csv.column("obj_value").value_or(0);
    CHECK(std::stod(fcsv.rows.front().at(i_full))
          == doctest::Approx(std::stod(plain_csv.rows.front().at(i_plain))));
  }

  SUBCASE("no sentinel in any file or log line")
  {
    const auto leaks = conf_leaks(out_sealed);
    for (const auto& l : leaks) {
      MESSAGE("leak: " << l);
    }
    CHECK(leaks.empty());
    CHECK(conf_leaks(c.dir / "sealed").empty());
    const auto tmp_leaks = conf_tmp_leaks(fs::temp_directory_path());
    for (const auto& l : tmp_leaks) {
      MESSAGE("temp-dir leak: " << l);
    }
    CHECK(tmp_leaks.empty());
    for (const auto& l : sealed.log) {
      CHECK_FALSE(l.contains(conf_price_sentinel));
      CHECK_FALSE(l.contains(conf_delta_sentinel));
    }
    // ... while the plaintext run does show them (the test is not vacuous).
    CHECK_FALSE(conf_leaks(out_plain).empty());
  }

  SUBCASE("no model / IIS / solver-log / core file")
  {
    CHECK_FALSE(conf_has_model_file(out_sealed));
    CHECK_FALSE(conf_has_model_file(c.dir / "sealed"));
    // The temp dir is shared with the other tests of this process: only
    // a model file the sealed run created counts.
    std::vector<fs::path> created;
    std::ranges::set_difference(conf_model_files(fs::temp_directory_path()),
                                tmp_models_before,
                                std::back_inserter(created));
    for (const auto& f : created) {
      MESSAGE("model file left in the temp dir: ", f.string());
    }
    CHECK(created.empty());
  }

  SUBCASE("the confidential parts are sealed to the operator")
  {
    CHECK_FALSE(fs::exists(out_sealed / "ReserveMarket/sscc_offer_audit.csv"));
    CHECK_FALSE(conf_any_shard_exists(out_sealed,
                                      "ReserveMarket/payment_sol_s0_p0.csv"));
    CHECK_FALSE(conf_any_shard_exists(out_sealed,
                                      "ReserveMarket/priority_dual_s0_p0.csv"));
    const auto sk = seal::load_secret_key_file(c.key);
    REQUIRE(sk.has_value());
    for (const auto* raw : {"ReserveMarket/sscc_offer_audit.csv.gtseal",
                            "ReserveMarket/sscc_offer_results_s0_p0.csv.gtseal",
                            "ReserveMarket/sscc_priority_dual_s0_p0.csv.gtseal",
                            "gtopt_state.confidential.json.gtseal",
                            "planning.confidential.json.gtseal"})
    {
      const auto name = conf_shard(out_sealed, raw);
      INFO(name);
      REQUIRE(fs::exists(out_sealed / name));
      const auto bytes = conf_read(out_sealed / name);
      const auto opened =
          seal::open(conf_bytes(bytes),
                     std::format("output:{}",
                                 std::string_view {name}.substr(
                                     0, std::string_view {name}.size() - 7)),
                     *sk);
      REQUIRE(opened.has_value());
    }
    const auto audit = seal::open(
        conf_bytes(conf_read(out_sealed
                             / "ReserveMarket/sscc_offer_audit.csv.gtseal")),
        "output:ReserveMarket/sscc_offer_audit.csv",
        *sk);
    REQUIRE(audit.has_value());
    CHECK((*audit)->view().contains(conf_price_sentinel));
    CHECK((*audit)->view().contains(conf_delta_sentinel));
    // The snapshot carries no market: the serializer still writes the
    // (empty) member names, but no market, offer, book name or δ is left;
    // the sealed part has them.
    const auto state = conf_read(out_sealed / "gtopt_state.json");
    REQUIRE_FALSE(state.empty());
    CHECK(state.contains(R"("reserve_market_array":[])"));
    CHECK(state.contains(R"("delta_array":[])"));
    for (const auto* marker : {"sscc",
                               "offer_table",
                               "offer_array",
                               "capacity_array",
                               "theta_array"})
    {
      INFO(marker);
      CHECK_FALSE(state.contains(marker));
    }
    CHECK_FALSE(state.contains(conf_price_sentinel));
    CHECK_FALSE(state.contains(conf_delta_sentinel));
  }

  SUBCASE("the manifest records the ciphertext and the key id")
  {
    const auto sk = seal::load_secret_key_file(c.key);
    REQUIRE(sk.has_value());
    const auto sources = ConfidentialMode::instance().sources();
    REQUIRE(sources.size() == 2);
    for (const auto& s : sources) {
      CHECK(s.key_id == sk->key_id());
      CHECK(s.path.ends_with(".gtseal"));
    }
  }
  ConfidentialMode::instance().reset();
  CHECK_FALSE(confidential_mode_active());
}

TEST_CASE("confidential mode: options that would leak are refused")  // NOLINT
{
  const ConfCase c("conf_refuse");
  const auto out = c.dir / "out";
  for (const auto* bad : {"lp_debug=true",
                          "lp_only=true",
                          "lp_error=true",
                          "lp_scales=summary",
                          "integrity_options.fingerprint_level=2",
                          "integrity_options.deterministic=true",
                          "sddp_options.fcut_log=true",
                          "solver_options.log_mode=detailed",
                          "solver_options.log_level=1"})
  {
    INFO(bad);
    const auto r = conf_run(c.opts("sealed", out, {bad}));
    REQUIRE_FALSE(r.result.has_value());
    CHECK(r.result.error().contains("confidential market mode"));
    CHECK_FALSE(conf_has_model_file(out));
  }
  {
    auto o = c.opts("sealed", out);
    o.lp_file = (out / "model.lp").string();
    const auto r = conf_run(o);
    REQUIRE_FALSE(r.result.has_value());
    CHECK(r.result.error().contains("--lp-file"));
    CHECK_FALSE(fs::exists(out / "model.lp"));
  }
  {
    auto o = c.opts("sealed", out);
    o.trace_log = (out / "trace.log").string();
    const auto r = conf_run(o);
    REQUIRE_FALSE(r.result.has_value());
  }
  ConfidentialMode::instance().reset();
}

TEST_CASE("confidential mode: --check-options does not echo sealed data")
{
  // `--check-options` prints the merged options on stdout; the operator
  // delta of the sealed planning file must not be among them (it is in
  // the clear for the plaintext case, so the check is not vacuous).
  const ConfCase c("conf_check_options");
  const auto out = c.dir / "out";
  const auto echo = [&](std::string_view sub)
  {
    auto o = c.opts(sub, out);
    o.check_options = true;
    std::ostringstream captured;
    auto* const old = std::cout.rdbuf(captured.rdbuf());
    const auto r = conf_run(o);
    std::cout.rdbuf(old);
    REQUIRE(r.result.has_value());
    CHECK(r.result.value_or(-1) == 0);
    return captured.str();
  };
  const auto plain = echo("plain");
  CHECK(conf_holds_digit_prefix(plain, "123456789"));
  ConfidentialMode::instance().reset();
  const auto sealed = echo("sealed");
  CHECK_FALSE(sealed.empty());
  CHECK_FALSE(sealed.contains(conf_delta_sentinel));
  CHECK_FALSE(conf_holds_digit_prefix(sealed, "123456"));
  ConfidentialMode::instance().reset();
}

TEST_CASE("confidential mode: debug logging is refused")  // NOLINT
{
  const ConfCase c("conf_debug");
  const test::LogCapture capture(256);
  spdlog::default_logger()->set_level(spdlog::level::debug);
  const auto r = gtopt_main(c.opts("sealed", c.dir / "out"));
  REQUIRE_FALSE(r.has_value());
  CHECK(r.error().contains("debug / trace logging"));
  // The message names the real flags; gtopt has no `--log-level`.
  CHECK(r.error().contains("--verbose"));
  CHECK(r.error().contains("SPDLOG_LEVEL"));
  CHECK_FALSE(r.error().contains("--log-level"));
  CHECK_FALSE(confidential_mode_active());
  ConfidentialMode::instance().reset();
}

TEST_CASE("confidential mode: key problems are reported")  // NOLINT
{
  const ConfCase c("conf_key");
  const auto out = c.dir / "out";
  SUBCASE("no key")
  {
    auto o = c.opts("sealed", out);
    o.decrypt_key_file.reset();
    const auto r = conf_run(o);
    REQUIRE_FALSE(r.result.has_value());
    CHECK(r.result.error().contains("no decrypt key"));
  }
  SUBCASE("wrong key")
  {
    const auto other = seal::SecretKey::generate();
    const auto kf = c.dir / "other.key";
    conf_write(kf, seal::format_secret_key(other));
#ifndef _WIN32
    ::chmod(kf.c_str(), 0600);
#endif
    auto o = c.opts("sealed", out);
    o.decrypt_key_file = kf.string();
    const auto r = conf_run(o);
    REQUIRE_FALSE(r.result.has_value());
    CHECK(r.result.error().contains("not sealed to this key"));
  }
#ifndef _WIN32
  SUBCASE("world-readable key")
  {
    ::chmod(c.key.c_str(), 0644);
    const auto r = conf_run(c.opts("sealed", out));
    REQUIRE_FALSE(r.result.has_value());
    CHECK(r.result.error().contains("permission bits"));
    ::chmod(c.key.c_str(), 0600);
  }
#endif
  SUBCASE("key from the environment")
  {
    auto o = c.opts("sealed", out);
    o.decrypt_key_file.reset();
    platform::set_env(std::string {kDecryptKeyFileEnv}, c.key.string());
    const auto r = conf_run(o);
    platform::unset_env(std::string {kDecryptKeyFileEnv});
    CHECK(r.result.has_value());
  }
  SUBCASE("a table sealed under another role is refused")
  {
    c.seal_to(c.dir / "sealed" / "ReserveMarket" / "offers.parquet.gtseal",
              conf_offers_parquet(),
              "table:ReserveMarket/other.parquet");
    const auto r = conf_run(c.opts("sealed", out));
    REQUIRE_FALSE(r.result.has_value());
    CHECK(r.result.error().contains("role mismatch"));
  }
  SUBCASE("plaintext and sealed twins are ambiguous")
  {
    conf_write(c.dir / "sealed" / "ReserveMarket" / "offers.parquet",
               conf_offers_parquet());
    const auto r = conf_run(c.opts("sealed", out));
    REQUIRE_FALSE(r.result.has_value());
    CHECK(r.result.error().contains("sealed twin"));
  }
  ConfidentialMode::instance().reset();
}

TEST_CASE("confidential mode: encrypt_outputs seals every output")  // NOLINT
{
  const ConfCase c("conf_encout");
  const auto out_conf = c.dir / "out_conf";
  const auto out_enc = c.dir / "out_enc";
  REQUIRE(conf_run(c.opts("sealed", out_conf)).result.has_value());
  const auto enc = conf_run(
      c.opts("sealed", out_enc, {"integrity_options.encrypt_outputs=true"}));
  if (!enc.result) {
    MESSAGE(enc.result.error());
  }
  REQUIRE(enc.result.has_value());

  // Only run metadata stays plaintext.
  for (const auto& f : conf_files(out_enc)) {
    const auto rel = f.lexically_relative(out_enc).generic_string();
    // pricing.csv: run metadata (run_metadata_output), the MIP pricing
    // provenance per cell with the reason cut to its category.
    const bool metadata = rel == "solution.csv" || rel == "solver_status.json"
        || rel == "pricing.csv" || rel == "README.md"
        || rel.starts_with("logs/") || rel.starts_with("gtopt_manifest")
        || rel.starts_with("gtopt_output");
    INFO(rel);
    CHECK((metadata || rel.ends_with(".gtseal")));
  }
  CHECK(conf_leaks(out_enc).empty());
  // The small CSV tables of the CSV helper (pricing.csv, risk_measure.csv,
  // block_time.csv, the AC reports) go through the output policy:
  // pricing.csv is run metadata and stays plain, the others are sealed.
  CHECK(run_metadata_output("pricing.csv"));
  CHECK_FALSE(run_metadata_output("risk_measure.csv"));
  CHECK_FALSE(run_metadata_output("block_time.csv"));
  CHECK_FALSE(run_metadata_output("ac_check_s0_p0.csv"));
  CHECK_FALSE(run_metadata_output("ReserveMarket/pricing.csv"));
  CHECK(fs::exists(out_enc / "pricing.csv")
        == fs::exists(out_conf / "pricing.csv"));
  CHECK_FALSE(fs::exists(out_enc / "pricing.csv.gtseal"));
  CHECK(ConfidentialMode::instance().output_policy(out_enc / "block_time.csv")
        == ConfidentialMode::OutputPolicy::sealed);
  CHECK(ConfidentialMode::instance().output_policy(out_enc / "pricing.csv")
        == ConfidentialMode::OutputPolicy::plain);

  const auto sk = seal::load_secret_key_file(c.key);
  REQUIRE(sk.has_value());
  const auto name =
      conf_shard(out_conf, "ReserveMarket/requirement_sol_s0_p0.csv");
  const auto sealed = conf_bytes(conf_read(out_enc / (name + ".gtseal")));
  const auto opened = seal::open(sealed, "output:" + name, *sk);
  REQUIRE(opened.has_value());
  CHECK(std::string {(*opened)->view()} == conf_read(out_conf / name));

  SUBCASE("a tampered output is detected")
  {
    auto bad = sealed;
    bad[bad.size() - 3] ^= 0x01U;
    CHECK_FALSE(seal::open(bad, "output:" + name, *sk).has_value());
  }
  SUBCASE("another key cannot read it")
  {
    const auto other = seal::SecretKey::generate();
    CHECK_FALSE(seal::open(sealed, "output:" + name, other).has_value());
  }
  ConfidentialMode::instance().reset();
}

TEST_CASE("confidential mode: encrypt_outputs needs sealed inputs")  // NOLINT
{
  const ConfCase c("conf_encplain");
  const auto r = conf_run(c.opts(
      "plain", c.dir / "out", {"integrity_options.encrypt_outputs=true"}));
  REQUIRE_FALSE(r.result.has_value());
  CHECK(r.result.error().contains("encrypt_outputs needs"));
  ConfidentialMode::instance().reset();
}

namespace
{

/// Raw (bidder-facing) offers of the conf case: market ids "ID-<cfg>" /
/// "S-<svc>", one block "ALL", c1/R- at the sentinel price.  Price only
/// (schema reserve_market_raw_prices/1, the default
/// offer_quantity_source = "availability"); @p with_mw adds the offered
/// maximum (schema reserve_market_raw_offers/1, "offer"), equal to the
/// capacity rows' Ō so both runs clear the same.
[[nodiscard]] std::string conf_raw_csv(bool with_tag,
                                       bool unmapped,
                                       bool with_mw = false)
{
  std::string s;
  if (with_tag) {
    s += with_mw ? "# gtopt_schema: reserve_market_raw_offers/1\n"
                 : "# gtopt_schema: reserve_market_raw_prices/1\n";
  }
  const auto mw = [&](std::string_view v)
  { return with_mw ? std::format("{},", v) : std::string {}; };
  s += std::format("config_id,service,day,block,band,{}price,owner\n",
                   with_mw ? "mw," : "");
  s += std::format("ID-c1,S-R+,0,ALL,1,{}2.0,p1\n", mw("20"));
  s += std::format("ID-c1,S-R-,0,ALL,1,{}987654.321,p1\n", mw("10"));
  s += std::format("ID-c3,S-R+,0,ALL,1,{}1.0,p3\n", mw("30"));
  s += std::format("ID-c3,S-R+,0,ALL,2,{}0,p3\n", mw("5"));
  if (unmapped) {
    s += std::format("ID-NOPE,S-R+,0,ALL,1,{}987654.321,p3\n", mw("5"));
  }
  return s;
}

/// The conf case with the plaintext mapping of the raw offers: market
/// ids, raw_offer_table; the capacity rows (the computed availability Ō)
/// stay plaintext, the operator's side of the book.
[[nodiscard]] std::string conf_raw_case_json()
{
  auto j = conf_case_json(R"("raw_offer_table": "raw")");
  const auto rep = [&](std::string_view from, std::string_view to)
  {
    const auto pos = j.find(from);
    REQUIRE(pos != std::string::npos);
    j.replace(pos, from.size(), to);
  };
  rep(R"({"name": "c1", "participant")",
      R"({"name": "c1", "market_id": "ID-c1", "participant")");
  rep(R"({"name": "c2", "participant")",
      R"({"name": "c2", "market_id": "ID-c2", "participant")");
  rep(R"({"name": "c3", "participant")",
      R"({"name": "c3", "market_id": "ID-c3", "participant")");
  rep(R"({"name": "R+", "reserve_zone")",
      R"({"name": "R+", "market_id": "S-R+", "reserve_zone")");
  rep(R"({"name": "R-", "reserve_zone")",
      R"({"name": "R-", "market_id": "S-R-", "reserve_zone")");
  return j;
}

}  // namespace

TEST_CASE("confidential mode: raw offers + mapping, in the clear and sealed")
// NOLINT
{
  const ConfCase c("conf_raw");
  const auto rawp = c.dir / "rawp";
  const auto raws = c.dir / "raws";
  for (const auto& d : {rawp, raws}) {
    fs::create_directories(d / "ReserveMarket");
    conf_write(d / "case.json", conf_raw_case_json());
  }
  conf_write(rawp / "delta.json", conf_delta_json());
  conf_write(rawp / "ReserveMarket" / "raw.csv",
             conf_raw_csv(/*with_tag=*/true, /*unmapped=*/false));
  c.seal_to(
      raws / "delta.json.gtseal", conf_delta_json(), "planning:delta.json");
  c.seal_to(raws / "ReserveMarket" / "raw.csv.gtseal",
            conf_raw_csv(/*with_tag=*/false, /*unmapped=*/true),
            "table:ReserveMarket/raw.csv");
  const auto opts =
      [&](const fs::path& base, std::string_view delta, const fs::path& out)
  {
    return MainOptions {
        .planning_files = {(base / "case.json").string(),
                           (base / delta).string()},
        .set_options = {"input_directory=" + base.string(),
                        "output_directory=" + out.string(),
                        "log_directory=" + (out / "logs").string()},
    };
  };

  // (1) the gtopt-form book in the clear
  const auto out_book = c.dir / "out_book";
  REQUIRE(conf_run(c.opts("plain", out_book)).result.has_value());

  // (2) plaintext raw table: no confidential mode
  const auto out_rawp = c.dir / "out_rawp";
  const auto r2 = conf_run(opts(rawp, "delta.json", out_rawp));
  if (!r2.result) {
    MESSAGE(r2.result.error());
  }
  REQUIRE(r2.result.has_value());
  CHECK_FALSE(confidential_mode_active());
  CHECK(conf_log_has(r2.log, "raw offers 'raw'"));

  // (3) sealed raw table (with one unmapped row: discarded and listed in
  // the sealed rejects only)
  const auto out_raws = c.dir / "out_raws";
  auto o3 = opts(raws, "delta.json.gtseal", out_raws);
  o3.decrypt_key_file = c.key.string();
  o3.bidder_keys_dir = c.signers.string();
  const auto r3 = conf_run(o3);
  if (!r3.result) {
    MESSAGE(r3.result.error());
  }
  REQUIRE(r3.result.has_value());
  CHECK(confidential_mode_active());

  for (const auto* raw : {"ReserveMarket/clearing_price_sol_s0_p0.csv",
                          "ReserveMarket/payment_total_sol_s0_p0.csv",
                          "ReserveMarket/requirement_sol_s0_p0.csv",
                          "ReserveMarket/bidder_mw_sol_s0_p0.csv",
                          "ReserveMarket/award_sol_s0_p0.csv",
                          "ReserveMarket/sscc_public_summary.csv"})
  {
    const auto name = conf_shard(out_book, raw);
    INFO(name);
    REQUIRE(fs::exists(out_book / name));
    CHECK(conf_read(out_book / name) == conf_read(out_rawp / name));
    if (std::string_view {name}.contains("award_sol")) {
      continue;  // confidential mode shows awarded offers only
    }
    if (std::string_view {name}.contains("clearing_price")
        || std::string_view {name}.contains("payment_total"))
    {
      // price-derived: sealed in confidential mode
      CHECK_FALSE(fs::exists(out_raws / name));
      CHECK(fs::exists(out_raws / (std::string {name} + ".gtseal")));
      continue;
    }
    if (std::string_view {name}.contains("public_summary")) {
      // offered MW sealed apart, the rest public
      conf_check_offered_mw(out_book, out_raws, c.key);
      continue;
    }
    CHECK(conf_read(out_book / name) == conf_read(out_raws / name));
  }
  CHECK(conf_read(out_book / "ReserveMarket" / "sscc_offer_audit.csv")
        == conf_read(out_rawp / "ReserveMarket" / "sscc_offer_audit.csv"));
  CHECK(fs::exists(out_rawp / "ReserveMarket" / "sscc_raw_offer_rejects.csv"));

  // (4) offer mode: the rows carry mw (= Ō here), the award is bounded by
  // min(mw, Ō·d): the same clearing as the price-only book.
  const auto rawq = c.dir / "rawq";
  fs::create_directories(rawq / "ReserveMarket");
  conf_write(rawq / "case.json", conf_raw_case_json());
  conf_write(rawq / "delta.json", conf_delta_json());
  conf_write(
      rawq / "ReserveMarket" / "raw.csv",
      conf_raw_csv(/*with_tag=*/true, /*unmapped=*/false, /*with_mw=*/true));
  const auto out_rawq = c.dir / "out_rawq";
  auto o4 = opts(rawq, "delta.json", out_rawq);
  o4.set_options.emplace_back(
      "reserve_market_options.offer_quantity_source=offer");
  const auto r4 = conf_run(o4);
  if (!r4.result) {
    MESSAGE(r4.result.error());
  }
  REQUIRE(r4.result.has_value());
  for (const auto* raw : {"ReserveMarket/clearing_price_sol_s0_p0.csv",
                          "ReserveMarket/bidder_mw_sol_s0_p0.csv",
                          "ReserveMarket/award_sol_s0_p0.csv"})
  {
    const auto name = conf_shard(out_book, raw);
    INFO(name);
    CHECK(conf_read(out_book / name) == conf_read(out_rawq / name));
  }
  CHECK(conf_leaks(out_raws).empty());
  CHECK(conf_leaks(raws).empty());
  for (const auto& l : r3.log) {
    CHECK_FALSE(l.contains("ID-NOPE"));
    CHECK_FALSE(l.contains(conf_price_sentinel));
  }
  const auto rej =
      out_raws / "ReserveMarket" / "sscc_raw_offer_rejects.csv.gtseal";
  REQUIRE(fs::exists(rej));
  const auto sk = seal::load_secret_key_file(c.key);
  REQUIRE(sk.has_value());
  const auto bytes = conf_bytes(conf_read(rej));
  const auto opened =
      seal::open(bytes, "output:ReserveMarket/sscc_raw_offer_rejects.csv", *sk);
  REQUIRE(opened.has_value());
  const auto text = std::string {(*opened)->view()};
  CHECK(text.contains("ID-NOPE"));
  CHECK(text.contains("unmapped_configuration"));
  CHECK_FALSE(text.contains("987654"));
  ConfidentialMode::instance().reset();
}

TEST_CASE("confidential mode: raw offer table errors")  // NOLINT
{
  const ConfCase c("conf_raw_err");
  const auto d = c.dir / "rawe";
  fs::create_directories(d / "ReserveMarket");
  conf_write(d / "case.json", conf_raw_case_json());
  const auto run = [&]
  {
    return conf_run(MainOptions {
        .planning_files = {(d / "case.json").string()},
        .set_options = {"input_directory=" + d.string(),
                        "output_directory=" + (c.dir / "out").string()},
    });
  };
  SUBCASE("unmapped id in the clear: an error naming the id, not the price")
  {
    conf_write(d / "ReserveMarket" / "raw.csv",
               conf_raw_csv(/*with_tag=*/true, /*unmapped=*/true));
    const auto r = run();
    REQUIRE_FALSE(r.result.has_value());
    CHECK(r.result.error().contains("ID-NOPE"));
    CHECK_FALSE(r.result.error().contains("987654"));
  }
  SUBCASE("an mw column under the default price-only offers")
  {
    conf_write(
        d / "ReserveMarket" / "raw.csv",
        conf_raw_csv(/*with_tag=*/false, /*unmapped=*/false, /*with_mw=*/true));
    const auto r = run();
    REQUIRE_FALSE(r.result.has_value());
    CHECK(r.result.error().contains("'mw' column"));
    CHECK(r.result.error().contains(R"(offer_quantity_source = "offer")"));
  }
  SUBCASE("the offers schema tag under the default names the option")
  {
    conf_write(
        d / "ReserveMarket" / "raw.csv",
        conf_raw_csv(/*with_tag=*/true, /*unmapped=*/false, /*with_mw=*/true));
    const auto r = run();
    REQUIRE_FALSE(r.result.has_value());
    CHECK(r.result.error().contains("reserve_market_raw_offers/1"));
    CHECK(r.result.error().contains(R"(offer_quantity_source = "offer")"));
  }
  SUBCASE("offer mode needs the mw column")
  {
    conf_write(d / "ReserveMarket" / "raw.csv",
               conf_raw_csv(/*with_tag=*/false, /*unmapped=*/false));
    auto r = conf_run(MainOptions {
        .planning_files = {(d / "case.json").string()},
        .set_options = {"input_directory=" + d.string(),
                        "output_directory=" + (c.dir / "out").string(),
                        "reserve_market_options.offer_quantity_source=offer"},
    });
    REQUIRE_FALSE(r.result.has_value());
    CHECK(r.result.error().contains("needs an 'mw' column"));
  }
  SUBCASE("wrong schema tag")
  {
    conf_write(d / "ReserveMarket" / "raw.csv",
               "# gtopt_schema: reserve_market_raw_offers/9\n"
                   + conf_raw_csv(/*with_tag=*/false, /*unmapped=*/false));
    const auto r = run();
    REQUIRE_FALSE(r.result.has_value());
    CHECK(r.result.error().contains("schema"));
  }
  SUBCASE("a .csv.zst raw table goes through the typed raw reader")
  {
    // The schema line and the text columns need the typed raw reader: the
    // generic numeric input reader would reject them.
    conf_write_zst(d / "ReserveMarket" / "raw.csv.zst",
                   conf_raw_csv(/*with_tag=*/true, /*unmapped=*/true));
    const auto r = run();
    REQUIRE_FALSE(r.result.has_value());
    CHECK(r.result.error().contains("ID-NOPE"));
    CHECK_FALSE(r.result.error().contains("987654"));
  }
  SUBCASE("the offers schema tag of a .csv.zst raw table is checked")
  {
    conf_write_zst(
        d / "ReserveMarket" / "raw.csv.zst",
        conf_raw_csv(/*with_tag=*/true, /*unmapped=*/false, /*with_mw=*/true));
    const auto r = run();
    REQUIRE_FALSE(r.result.has_value());
    CHECK(r.result.error().contains("reserve_market_raw_offers/1"));
  }
  SUBCASE("a .csv.zst raw table next to its sealed twin")
  {
    conf_write_zst(d / "ReserveMarket" / "raw.csv.zst",
                   conf_raw_csv(/*with_tag=*/true, /*unmapped=*/false));
    c.seal_to(d / "ReserveMarket" / "raw.csv.gtseal",
              conf_raw_csv(/*with_tag=*/false, /*unmapped=*/false),
              "table:ReserveMarket/raw.csv");
    const auto r = run();
    REQUIRE_FALSE(r.result.has_value());
    CHECK(r.result.error().contains("sealed twin"));
  }
  SUBCASE("a plaintext raw table next to its sealed twin")
  {
    conf_write(d / "ReserveMarket" / "raw.csv",
               conf_raw_csv(/*with_tag=*/true, /*unmapped=*/false));
    c.seal_to(d / "ReserveMarket" / "raw.csv.gtseal",
              conf_raw_csv(/*with_tag=*/false, /*unmapped=*/false),
              "table:ReserveMarket/raw.csv");
    const auto r = run();
    REQUIRE_FALSE(r.result.has_value());
    CHECK(r.result.error().contains("sealed twin"));
  }
  ConfidentialMode::instance().reset();
}

TEST_CASE("confidential mode: bidder signatures on sealed inputs")  // NOLINT
{
  const ConfCase c("conf_sig");
  const auto out = c.dir / "out";
  const auto offers =
      c.dir / "sealed" / "ReserveMarket" / "offers.parquet.gtseal";
  auto sig = offers;
  sig += ".minisig";
  const auto refused = [&](const ConfRun& r, std::string_view what)
  {
    REQUIRE_FALSE(r.result.has_value());
    const auto& e = r.result.error();
    INFO(e);
    CHECK(e.contains(what));
    CHECK(e.contains("offers.parquet.gtseal"));  // names the file
    CHECK_FALSE(e.contains(conf_price_sentinel));  // never the content
    CHECK_FALSE(e.contains(conf_delta_sentinel));
  };

  SUBCASE("valid signature: the signer is recorded")
  {
    const auto r = conf_run(c.opts("sealed", out));
    REQUIRE(r.result.has_value());
    const auto sources = ConfidentialMode::instance().sources();
    REQUIRE_FALSE(sources.empty());
    for (const auto& s : sources) {
      CHECK(s.signer_key_id == c.signer.key_id_hex());
    }
  }
  SUBCASE("missing signature")
  {
    fs::remove(sig);
    refused(conf_run(c.opts("sealed", out)), "unsigned");
  }
  SUBCASE("missing signature, require_bidder_signature = false")
  {
    fs::remove(sig);
    const auto r = conf_run(c.opts(
        "sealed", out, {"integrity_options.require_bidder_signature=false"}));
    CHECK(r.result.has_value());
    CHECK(conf_log_has(r.log, "is unsigned"));
  }
  SUBCASE("signed by a key outside the allow-list")
  {
    const auto other = conf_signer();
    conf_sign(offers, other);
    const auto r = conf_run(c.opts("sealed", out));
    refused(r, "rejected");
    CHECK(r.result.error().contains(other.key_id_hex()));
  }
  SUBCASE("a bad signature is refused even when not required")
  {
    conf_sign(offers, conf_signer());
    refused(
        conf_run(c.opts("sealed",
                        out,
                        {"integrity_options.require_bidder_signature=false"})),
        "rejected");
  }
  SUBCASE("tampered after signing")
  {
    auto bytes = conf_read(offers);
    auto& mid = bytes[bytes.size() / 2];
    mid = static_cast<char>(static_cast<unsigned char>(mid) ^ 0x01U);
    conf_write(offers, bytes);
    refused(conf_run(c.opts("sealed", out)), "rejected");
  }
  SUBCASE("no allow-list")
  {
    auto o = c.opts("sealed", out);
    o.bidder_keys_dir.reset();
    const auto r = conf_run(o);  // the first sealed file opened fails
    REQUIRE_FALSE(r.result.has_value());
    CHECK(r.result.error().contains("allow-list"));
    CHECK_FALSE(r.result.error().contains(conf_delta_sentinel));
  }
  ConfidentialMode::instance().reset();
}

TEST_CASE("confidential mode: pricing.csv reason carries no values")  // NOLINT
{
  PricingOutcome o;
  o.requested = PricingMode::relaxed;
  o.fallback = true;
  o.reason = "pricing LP solve failed: row bound 987654.321 infeasible";
  // The reason is the last pricing.csv cell (the Arrow writer's input).
  const auto reason = [&](bool confidential)
  { return pricing_csv_cells(1, 1, o, confidential).back(); };
  CHECK(reason(true) == pricing_reason_text(o.reason, /*confidential=*/true));
  CHECK(reason(false).contains("987654.321"));  // in the clear: unchanged
  CHECK_FALSE(reason(true).contains("987654"));
  CHECK(reason(true) == "pricing LP solve failed");
  o.reason = "pricing LP not optimal (status 3, 987654.321)";
  CHECK(reason(true) == "pricing LP not optimal");
  o.reason = "bound 987654.321 hit";
  CHECK_FALSE(reason(true).contains("987654"));
  CHECK(reason(true) == kRedacted);
  o.reason.clear();
  CHECK(reason(true).empty());
}

TEST_CASE(  // NOLINT
    "confidential mode: no plaintext output lets a sentinel be inferred")
{
  // The conf case clears ONE bidder offer per service and hour; c1/R- is
  // priced at the sentinel (model price = sentinel × gamma 0.5) and is
  // awarded (bidders have priority).  Under pay-as-bid the requirement
  // dual, the clearing price, the payment and the objective all carry
  // it, scaled by gamma, the MW and the duration.  No plaintext file and
  // no log line (at the highest level allowed, info) may hold any of
  // these values; the objective is withheld, so "objective minus public
  // costs" has nothing to start from.
  //
  // Probes are number tokens, not substrings: a short objective (the
  // reference case clears at a few hundred, ε terms on 60 MW at 10) is
  // found by chance inside a timing,
  // an RSS sample or a SHA-256 of solver_status.json.  g1 costs
  // conf_infer_g1_cost here, so the objective is a distinctive number.
  const ConfCase c("conf_infer", conf_infer_g1_cost);
  const auto out_plain = c.dir / "out_plain";
  const auto out_sealed = c.dir / "out_sealed";
  const auto plain = conf_run(c.opts("plain", out_plain));
  REQUIRE(plain.result.has_value());
  const auto sealed = conf_run(c.opts("sealed", out_sealed));
  REQUIRE(sealed.result.has_value());
  REQUIRE(confidential_mode_active());

  // The leading digits of every value derived from the sentinel:
  // p, p·γ, ×10 MW, ×duration 1 (p = 987654.321, p·γ = 493827.1605).
  const std::vector<std::string> derived {"987654", "493827"};
  const auto holds_derived = [&](std::string_view text)
  {
    return std::ranges::any_of(derived,
                               [&](const auto& d)
                               { return conf_holds_digit_prefix(text, d); });
  };

  // Not vacuous: the plaintext run shows them (audit, clearing price,
  // duals, objective).
  CHECK(std::ranges::any_of(conf_files(out_plain),
                            [&](const fs::path& f)
                            { return holds_derived(conf_read(f)); }));

  // The objective of the clear run, as a number in any formatting.
  const auto plain_csv = read_csv_strings(conf_read(out_plain / "solution.csv"))
                             .value_or(CsvStrings {});
  REQUIRE_FALSE(plain_csv.rows.empty());
  const double obj = std::stod(
      plain_csv.rows.front().at(plain_csv.column("obj_value").value_or(0)));
  INFO(std::format("plain objective: {}", obj));
  // Distinctive: g1's cost shows in it (60 MW at a cost with 8
  // significant digits), so no counter, timing or size equals it.
  CHECK(obj > 600.0);
  CHECK(std::format("{:.10g}", obj).size() >= 8);
  // Not vacuous: the clear run's own solution.csv holds it.
  CHECK(conf_holds_number(conf_read(out_plain / "solution.csv"), obj));

  for (const auto& f : conf_files(out_sealed)) {
    if (f.filename().string().ends_with(".gtseal")) {
      continue;
    }
    const auto text = conf_read(f);
    INFO(f.string());
    CHECK_FALSE(holds_derived(text));
    CHECK_FALSE(conf_holds_number(text, obj));
  }
  for (const auto& l : sealed.log) {
    INFO(l);
    CHECK_FALSE(holds_derived(l));
    CHECK_FALSE(conf_holds_number(l, obj));
  }
  // The post-solve statistics (gtopt_lp_runner.cpp, log_post_solve_stats)
  // print the objective in a clear run and withhold it in confidential
  // mode.
  const auto obj_lines = [](const std::vector<std::string>& log)
  {
    std::vector<std::string> out;
    for (const auto& l : log) {
      if (l.contains("Obj (scaled)") || l.contains("Obj (unscaled)")) {
        out.push_back(l);
      }
    }
    return out;
  };
  const auto plain_obj = obj_lines(plain.log);
  const auto sealed_obj = obj_lines(sealed.log);
  CHECK(plain_obj.size() == 2);
  CHECK(std::ranges::none_of(
      plain_obj, [](const auto& l) { return l.contains(kRedacted); }));
  REQUIRE(sealed_obj.size() == 2);
  for (const auto& l : sealed_obj) {
    INFO(l);
    CHECK(l.contains(kRedacted));
  }
  // solution.csv: the objective column is there but empty.
  const auto pub = read_csv_strings(conf_read(out_sealed / "solution.csv"))
                       .value_or(CsvStrings {});
  REQUIRE_FALSE(pub.rows.empty());
  CHECK(pub.rows.front().at(pub.column("obj_value").value_or(0)).empty());
  ConfidentialMode::instance().reset();
}

TEST_CASE("confidential mode: sentinel probes match numbers, not digits")
// NOLINT
{
  // A sealed-run solver_status.json: timings, RSS samples and digests.
  // A short objective, say 604, is in none of them as a number, though
  // a substring probe finds "604" five times.
  constexpr std::string_view status = R"({
  "gtopt_revision": "e39132667",
  "solver_plugins": [{"name": "highs", "sha256": "9f3a604c1e", "build_id": "a6040b"}],
  "elapsed_s": 0.604,
  "scene_times": [1.6043],
  "realtime": {"timestamps": [0.500, 2604.125], "process_rss_mb": [612]}
})";
  REQUIRE(status.contains("604"));

  SUBCASE("a coincidental digit run does not trigger")
  {
    CHECK_FALSE(conf_holds_number(status, 604.0));
    CHECK_FALSE(conf_holds_number(status, 4.0));
    CHECK_FALSE(conf_holds_number(status, 9.0));  // "9f3a..."
    CHECK_FALSE(conf_holds_digit_prefix(R"({"id": "x4938271f"})", "493827"));
    CHECK_FALSE(conf_holds_number("version 1.604.2", 604.0));
  }

  SUBCASE("the real value triggers, in any formatting")
  {
    CHECK(conf_holds_number(status, 0.604));  // the timing itself
    CHECK(conf_holds_number(status, 612.0));
    for (const auto* text : {R"({"obj": 604})",
                             R"({"obj": 604.0})",
                             "obj=6.04e+02",
                             "Obj (unscaled): -604",
                             "obj,604\n",
                             "price_604"})
    {
      INFO(text);
      CHECK(conf_holds_number(text, 604.0));
    }
    CHECK(conf_holds_number("620.3096800000001", 620.30968));
    CHECK_FALSE(conf_holds_number("620.3097", 620.30968));
  }

  SUBCASE("derived leading digits, as numbers")
  {
    CHECK(conf_holds_digit_prefix("price,493827.1605", "493827"));
    CHECK(conf_holds_digit_prefix("payment 4938271.605", "493827"));
    CHECK(conf_holds_digit_prefix("x=-0.00987654321", "987654"));
    CHECK(conf_holds_digit_prefix("9.87654321e+05", "987654"));
    CHECK_FALSE(conf_holds_digit_prefix("1987654", "987654"));
  }
}

TEST_CASE("price_revealing_output classification")  // NOLINT
{
  CHECK(price_revealing_output("Generator", "generation_cost", false));
  CHECK(price_revealing_output("ReserveProvision", "uprovision_dual", false));
  CHECK(price_revealing_output("ReserveZone", "urequirement_dual", false));
  CHECK_FALSE(price_revealing_output("ReserveZone", "urequirement_dual", true));
  CHECK(price_revealing_output("ReserveZone", "urequirement_cost", true));
  CHECK_FALSE(price_revealing_output("Bus", "balance_dual", false));
  CHECK_FALSE(price_revealing_output("Line", "capacityp_dual", false));
  CHECK(price_revealing_output("Commitment", "status_dual", false));
  CHECK(price_revealing_output("ReserveMarket", "clearing_price_sol", false));
  CHECK_FALSE(
      price_revealing_output("ReserveMarket", "clearing_price_sol", true));
  CHECK(price_revealing_output("ReserveMarket", "payment_total_sol", true));
  CHECK(price_revealing_output("ReserveMarket", "payment_sol", false));
  CHECK_FALSE(price_revealing_output("ReserveMarket", "award_sol", false));
  CHECK_FALSE(price_revealing_output("Generator", "generation_sol", false));
  CHECK_FALSE(
      price_revealing_output("ReserveMarket", "x_public_summary", false));

  const auto cf = [](std::string_view p)
  {
    return output_class_field(fs::path {p})
        .value_or(std::pair<std::string, std::string> {});
  };
  CHECK(cf("Bus/balance_dual_s0_p0.csv")
        == std::pair<std::string, std::string> {"Bus", "balance_dual"});
  CHECK(cf("Bus/balance_dual_s12_p3.csv.zst")
        == std::pair<std::string, std::string> {"Bus", "balance_dual"});
  // per_scene spellings (no `_p<M>` tag, no `phase=` directory).
  CHECK(cf("Bus/balance_dual_s12.csv.zst")
        == std::pair<std::string, std::string> {"Bus", "balance_dual"});
  CHECK(cf("Bus/balance_dual.parquet/scene=1/part.parquet")
        == std::pair<std::string, std::string> {"Bus", "balance_dual"});
  CHECK(cf("Bus/balance_dual.parquet/scene=1/phase=1/part.parquet")
        == std::pair<std::string, std::string> {"Bus", "balance_dual"});
  CHECK(cf("L1_x/ReserveZone/urequirement_dual.parquet/scene=1/phase=1/"
           "part.parquet")
        == std::pair<std::string, std::string> {"ReserveZone",
                                                "urequirement_dual"});
  CHECK(cf("ReserveMarket/sscc_public_summary.parquet")
        == std::pair<std::string, std::string> {"ReserveMarket",
                                                "sscc_public_summary"});
  // output_partition = per_scene: no phase in the path.
  CHECK(cf("Bus/balance_dual_s7.csv.gz")
        == std::pair<std::string, std::string> {"Bus", "balance_dual"});
  CHECK(cf("ReserveZone/urequirement_dual_s12.csv")
        == std::pair<std::string, std::string> {"ReserveZone",
                                                "urequirement_dual"});
  CHECK(cf("Bus/balance_dual.parquet/scene=1/part.parquet")
        == std::pair<std::string, std::string> {"Bus", "balance_dual"});
  CHECK_FALSE(output_class_field(fs::path {"solution.csv"}).has_value());
}
