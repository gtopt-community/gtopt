// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_file_io.cpp
 * @brief     gtopt::fio: every failure class, by seam and by real condition
 * @copyright Copyright (c) 2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include <arrow/api.h>
#include <arrow/io/interfaces.h>
#include <doctest/doctest.h>
#include <gtopt/atomic_file.hpp>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/json/json_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/platform/file_ops.hpp>
#include <parquet/properties.h>
#include <sys/stat.h>

#include "fault_injection.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;
namespace afd = gtopt::atomic_file_detail;

ssize_t fio_t_write_enospc(int /*fd*/, const void* /*b*/, std::size_t /*n*/)
{
  errno = ENOSPC;
  return -1;
}

int fio_t_fsync_eio(int /*fd*/)
{
  errno = EIO;
  return -1;
}

int fio_t_rename_exdev(const char* /*from*/, const char* /*to*/)
{
  errno = EXDEV;
  return -1;
}

struct FioSeamGuard
{
  afd::Seams saved;
  explicit FioSeamGuard(const afd::Seams& s)
      : saved(afd::set_seams(s))
  {
  }
  FioSeamGuard(const FioSeamGuard&) = delete;
  FioSeamGuard& operator=(const FioSeamGuard&) = delete;
  FioSeamGuard(FioSeamGuard&&) = delete;
  FioSeamGuard& operator=(FioSeamGuard&&) = delete;
  ~FioSeamGuard() { std::ignore = afd::set_seams(saved); }
};

struct FioStreamFaultGuard
{
  FioStreamFaultGuard(int nth, int err)
  {
    fio::fio_detail::set_stream_fault(nth, err);
  }
  FioStreamFaultGuard(const FioStreamFaultGuard&) = delete;
  FioStreamFaultGuard& operator=(const FioStreamFaultGuard&) = delete;
  FioStreamFaultGuard(FioStreamFaultGuard&&) = delete;
  FioStreamFaultGuard& operator=(FioStreamFaultGuard&&) = delete;
  ~FioStreamFaultGuard() { fio::fio_detail::set_stream_fault(-1, 0); }
};

struct FioPolicyGuard
{
  OutputFsync saved {fio::fsync_policy()};
  explicit FioPolicyGuard(OutputFsync p) { fio::set_fsync_policy(p); }
  FioPolicyGuard(const FioPolicyGuard&) = delete;
  FioPolicyGuard& operator=(const FioPolicyGuard&) = delete;
  FioPolicyGuard(FioPolicyGuard&&) = delete;
  FioPolicyGuard& operator=(FioPolicyGuard&&) = delete;
  ~FioPolicyGuard() { fio::set_fsync_policy(saved); }
};

/// chmod @p dir to @p mode for the scope, then back to 0755.
struct FioChmodGuard
{
  fs::path dir;
  FioChmodGuard(fs::path d, mode_t mode)
      : dir(std::move(d))
  {
    ::chmod(dir.c_str(), mode);
  }
  FioChmodGuard(const FioChmodGuard&) = delete;
  FioChmodGuard& operator=(const FioChmodGuard&) = delete;
  FioChmodGuard(FioChmodGuard&&) = delete;
  FioChmodGuard& operator=(FioChmodGuard&&) = delete;
  ~FioChmodGuard() { ::chmod(dir.c_str(), 0755); }
};

/// Set (or unset) an environment variable for the scope.
struct FioEnvGuard
{
  std::string name;
  std::optional<std::string> saved;
  FioEnvGuard(std::string n, const std::optional<std::string>& value)
      : name(std::move(n))
  {
    // NOLINTNEXTLINE(concurrency-mt-unsafe)
    if (const char* old = std::getenv(name.c_str()); old != nullptr) {
      saved = old;
    }
    if (value) {
      ::setenv(name.c_str(), value->c_str(), 1);  // NOLINT
    } else {
      ::unsetenv(name.c_str());  // NOLINT
    }
  }
  FioEnvGuard(const FioEnvGuard&) = delete;
  FioEnvGuard& operator=(const FioEnvGuard&) = delete;
  FioEnvGuard(FioEnvGuard&&) = delete;
  FioEnvGuard& operator=(FioEnvGuard&&) = delete;
  ~FioEnvGuard()
  {
    if (saved) {
      ::setenv(name.c_str(), saved->c_str(), 1);  // NOLINT
    } else {
      ::unsetenv(name.c_str());  // NOLINT
    }
  }
};

/// A producer writing @p text.
[[nodiscard]] fio::ArrowProducer fio_t_text(std::string text)
{
  return [t = std::move(text)](arrow::io::OutputStream& out)
  { return out.Write(t.data(), static_cast<std::int64_t>(t.size())); };
}

[[nodiscard]] std::shared_ptr<arrow::Table> fio_t_table(std::int64_t rows)
{
  arrow::DoubleBuilder b;
  for (std::int64_t i = 0; i < rows; ++i) {
    // incompressible enough: the low bits vary
    std::ignore = b.Append(static_cast<double>(i) * 1.000000123456789);
  }
  std::shared_ptr<arrow::Array> arr;
  std::ignore = b.Finish(&arr);
  return arrow::Table::Make(
      arrow::schema({arrow::field("v", arrow::float64())}), {arr});
}

[[nodiscard]] bool fio_t_is_parquet(const fs::path& p)
{
  const auto s = test::fi_slurp(p);
  return s.size() > 8 && s.starts_with("PAR1") && s.ends_with("PAR1");
}

constexpr const char* fio_t_env = "GTOPT_TEST_FIO_FSIZE_DIR";
constexpr const char* fio_t_body =
    "fio: writes under a file-size cap (spawned)";

}  // namespace

TEST_CASE("fio: errors carry the path, the operation and the errno")  // NOLINT
{
  CHECK(fio::errno_in_text("IOError: Error writing bytes to file. Detail: "
                           "[errno 28] No space left on device")
        == ENOSPC);
  CHECK(fio::errno_in_text("cannot write x: Permission denied (EACCES)")
        == EACCES);
  CHECK(fio::errno_in_text("Input/output error (errno 5)") == EIO);
  CHECK(fio::errno_in_text("no errno here") == 0);
  CHECK(fio::errno_in_text("EACCES without parentheses") == 0);

  const auto e = fio::make_error("/x/y.csv", fio::FileOp::rename, "boom");
  CHECK(e.message() == "cannot rename /x/y.csv: boom");
  const auto f = fio::make_error(
      "/x/y.csv", fio::FileOp::write, "cannot write /x/y.csv: (ENOSPC)");
  CHECK(f.errnum == ENOSPC);
  CHECK(f.message() == "cannot write /x/y.csv: (ENOSPC)");
}

TEST_CASE("fio: the fsync policy decides per file class")  // NOLINT
{
  {
    const FioPolicyGuard p {OutputFsync::critical};
    CHECK(fio::fsync_for(fio::FileClass::critical));
    CHECK_FALSE(fio::fsync_for(fio::FileClass::bulk));
    const auto o = fio::atomic_options(fio::FileClass::critical);
    CHECK(o.sync_data);
    CHECK(o.sync_directory);
    CHECK_FALSE(fio::atomic_options(fio::FileClass::bulk).sync_data);
  }
  {
    const FioPolicyGuard p {OutputFsync::none};
    CHECK_FALSE(fio::fsync_for(fio::FileClass::critical));
  }
  {
    const FioPolicyGuard p {OutputFsync::all};
    CHECK(fio::fsync_for(fio::FileClass::bulk));
  }
  // the default of the process
  CHECK(fio::fsync_policy() == OutputFsync::critical);
}

TEST_CASE(
    "fio: write_atomic, ENOSPC and fsync EIO keep the old file")  // NOLINT
{
  const auto dir = test::unique_test_dir("fio_write_atomic");
  const auto f = dir / "state.json";
  REQUIRE(fio::write_atomic(f, "old"));
  {
    const FioSeamGuard seam {afd::Seams {.write_fn = fio_t_write_enospc}};
    const auto r = fio::write_atomic(f, "new");
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().errnum == ENOSPC);
    CHECK(r.error().message().contains(f.string()));
  }
  {
    const FioSeamGuard seam {afd::Seams {.fsync_fn = fio_t_fsync_eio}};
    const auto r = fio::write_atomic(f, "new", fio::FileClass::critical);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().errnum == EIO);
    // a bulk file under `critical` is not fsync'ed: the seam is not hit
    CHECK(fio::write_atomic(f, "bulk", fio::FileClass::bulk));
  }
  CHECK(test::fi_slurp(f) == "bulk");
  {
    // EXDEV can only come from rename(2): reported, old file kept
    const FioSeamGuard seam {afd::Seams {.rename_fn = fio_t_rename_exdev}};
    const auto r = fio::write_atomic(
        f, "x", fio::FileClass::critical, {.try_o_tmpfile = false});
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().errnum == EXDEV);
  }
  CHECK(test::fi_slurp(f) == "bulk");
  CHECK(test::fi_tmp_leftovers(dir) == 0);
  fs::remove_all(dir);
}

TEST_CASE("fio: EACCES on a read-only directory, real condition")  // NOLINT
{
  if (test::fi_permissions_bypassed()) {
    MESSAGE("running as root: permission bits are not enforced, skipped");
    return;
  }
  const auto dir = test::unique_test_dir("fio_eacces");
  const auto ro = dir / "ro";
  fs::create_directories(ro);
  REQUIRE(fio::write_atomic(ro / "old.csv", "old"));
  {
    const FioChmodGuard lock {ro, 0500};
    const auto w = fio::write_atomic(ro / "old.csv", "new");
    REQUIRE_FALSE(w.has_value());
    CHECK(w.error().errnum == EACCES);
    CHECK(w.error().message().contains("old.csv"));

    const auto o = fio::write_output_atomic(ro / "t.csv", fio_t_text("a\n"));
    REQUIRE_FALSE(o.has_value());
    CHECK(o.error().errnum == EACCES);

    const auto m = fio::ensure_dir(ro / "sub");
    REQUIRE_FALSE(m.has_value());
    CHECK(m.error().op == fio::FileOp::mkdir);

    const auto p = fio::preflight_output_dir(ro / "out", 0);
    REQUIRE_FALSE(p.has_value());
    CHECK(p.error().message().contains("out"));
  }
  CHECK(test::fi_slurp(ro / "old.csv") == "old");
  CHECK_FALSE(fs::exists(ro / "t.csv"));
  CHECK(test::fi_tmp_leftovers(dir) == 0);
  fs::remove_all(dir);
}

TEST_CASE("fio: write_output_atomic stages and commits")  // NOLINT
{
  const auto dir = test::unique_test_dir("fio_output");
  const auto f = dir / "sub" / "deeper" / "solution.csv";
  // the parent directory is created (also when removed mid-run)
  auto r = fio::write_output_atomic(f, fio_t_text("a,b\n1,2\n"));
  REQUIRE(r.has_value());
  CHECK(r.value_or(fs::path {}) == f);
  CHECK(test::fi_slurp(f) == "a,b\n1,2\n");
  fs::remove_all(dir / "sub");
  REQUIRE(fio::write_output_atomic(f, fio_t_text("old\n")));

  // the staging name is a sibling: the rename never crosses a file system
  CHECK(staging_path_of(f).parent_path() == f.parent_path());

  SUBCASE("a failed write keeps the previous version")
  {
    const FioStreamFaultGuard fault {1, ENOSPC};
    const auto w = fio::write_output_atomic(f, fio_t_text("new\n"));
    REQUIRE_FALSE(w.has_value());
    CHECK(w.error().errnum == ENOSPC);
    CHECK(w.error().message().contains("solution.csv"));
  }
  SUBCASE("a failed close (NFS / EDQUOT at close) keeps it too")
  {
    const FioStreamFaultGuard fault {0, EDQUOT};
    const auto w = fio::write_output_atomic(f, fio_t_text("new\n"));
    REQUIRE_FALSE(w.has_value());
    CHECK(w.error().errnum == EDQUOT);
  }
  SUBCASE("a producer that fails or throws")
  {
    const auto w = fio::write_output_atomic(
        f,
        [](arrow::io::OutputStream& out)
        {
          std::ignore = out.Write("partial", 7);
          return arrow::Status::IOError("producer failed");
        });
    CHECK_FALSE(w.has_value());
    const auto t = fio::write_output_atomic(
        f,
        [](arrow::io::OutputStream& /*out*/) -> arrow::Status
        { throw std::runtime_error {"producer threw"}; });
    REQUIRE_FALSE(t.has_value());
    CHECK(t.error().detail.contains("producer threw"));
  }
  CHECK(test::fi_slurp(f) == "old\n");
  CHECK(test::fi_tmp_leftovers(dir) == 0);
  CHECK_FALSE(fs::exists(staging_path_of(f)));
  fs::remove_all(dir);
}

TEST_CASE(
    "fio: write_output_atomic fsyncs bulk files only under all")  // NOLINT
{
  const auto dir = test::unique_test_dir("fio_output_fsync");
  const auto f = dir / "x.csv";
  // the staged commit fsyncs by name; a staging file that vanished
  // before its fsync is reported, never renamed
  const FioPolicyGuard p {OutputFsync::all};
  REQUIRE(fio::write_output_atomic(f, fio_t_text("1\n")));
  CHECK(test::fi_slurp(f) == "1\n");
  const FioPolicyGuard q {OutputFsync::none};
  REQUIRE(fio::write_output_atomic(f, fio_t_text("2\n")));
  CHECK(test::fi_slurp(f) == "2\n");
  fs::remove_all(dir);
}

TEST_CASE("fio: write_parquet_atomic, fsync EIO keeps the old file")  // NOLINT
{
  const auto dir = test::unique_test_dir("fio_parquet");
  const auto f = dir / "cuts.parquet";
  const auto table = fio_t_table(1000);
  REQUIRE(fio::write_parquet_atomic(f, *table, nullptr, nullptr));
  REQUIRE(fio_t_is_parquet(f));
  const auto before = test::fi_slurp(f);
  {
    const FioSeamGuard seam {afd::Seams {.fsync_fn = fio_t_fsync_eio}};
    const auto r = fio::write_parquet_atomic(
        f, *fio_t_table(10), nullptr, nullptr, fio::FileClass::critical);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().errnum == EIO);
  }
  CHECK(test::fi_slurp(f) == before);
  CHECK(test::fi_tmp_leftovers(dir) == 0);
  fs::remove_all(dir);
}

TEST_CASE("fio: ensure_dir, disk_space and the pre-flight")  // NOLINT
{
  const auto dir = test::unique_test_dir("fio_dirs");
  CHECK(fio::ensure_dir(dir / "a" / "b"));
  CHECK(fs::is_directory(dir / "a" / "b"));
  CHECK(fio::ensure_dir(dir / "a"));  // existing: fine
  {
    std::ofstream(dir / "file") << "x";
    const auto r = fio::ensure_dir(dir / "file");
    REQUIRE_FALSE(r.has_value());
  }
  const auto space = fio::disk_space(dir);
  REQUIRE(space.has_value());
  CHECK(space.value_or(fio::DiskSpace {}).capacity_bytes > 0);
  CHECK_FALSE(fio::disk_space(dir / "missing").has_value());

  const auto ok = fio::preflight_output_dir(dir / "out", 0);
  REQUIRE(ok.has_value());
  CHECK_FALSE(ok.value_or(fio::PreflightReport {}).low_space);
  CHECK(fs::is_directory(dir / "out"));
  CHECK(fs::is_empty(dir / "out"));  // the probe was removed

  // a threshold above any disk: a warning flag, never an error
  const auto low = fio::preflight_output_dir(dir / "out", UINT64_MAX);
  REQUIRE(low.has_value());
  CHECK(low.value_or(fio::PreflightReport {}).low_space);

  // an existing FILE where the directory should be: an error before solve
  CHECK_FALSE(fio::preflight_output_dir(dir / "file", 0).has_value());
  fs::remove_all(dir);
}

TEST_CASE("fio: temp_dir falls back when TMPDIR is missing")  // NOLINT
{
  const auto dir = test::unique_test_dir("fio_tmpdir");
  {
    const FioEnvGuard env {"TMPDIR", dir.string()};
    CHECK(fio::temp_dir(dir / "fallback").value_or(fs::path {}) == dir);
  }
  {
    const FioEnvGuard env {"TMPDIR", (dir / "missing").string()};
    const auto t = fio::temp_dir(dir / "fallback");
    REQUIRE(t.has_value());
    CHECK(t.value_or(fs::path {}) == dir / "fallback");
  }
  {
    std::ofstream(dir / "afile") << "x";
    const FioEnvGuard env {"TMPDIR", (dir / "missing").string()};
    const auto t = fio::temp_dir(dir / "afile");
    REQUIRE_FALSE(t.has_value());
    CHECK(t.error().message().contains("missing"));
  }
  if (!test::fi_permissions_bypassed()) {
    const auto ro = dir / "ro";
    fs::create_directories(ro);
    const FioChmodGuard lock {ro, 0500};
    const FioEnvGuard env {"TMPDIR", ro.string()};
    CHECK(fio::temp_dir(dir / "fb").value_or(fs::path {}) == dir / "fb");
  }
  fs::remove_all(dir);
}

TEST_CASE("fio: EXDEV is reported by replace_file, source kept")  // NOLINT
{
  // Real condition: two file systems.  The layer never needs this path
  // (staging always beside the target), but a stray caller must see
  // EXDEV, not a lost file.
  const fs::path shm {"/dev/shm"};
  std::error_code ec;
  if (!fs::is_directory(shm, ec)) {
    MESSAGE("/dev/shm not available, skipped");
    return;
  }
  const auto dir = test::unique_test_dir("fio_exdev");
  struct stat a {};
  struct stat b {};
  if (::stat(dir.c_str(), &a) != 0 || ::stat(shm.c_str(), &b) != 0
      || a.st_dev == b.st_dev)
  {
    MESSAGE("TMPDIR and /dev/shm are one file system, skipped");
    fs::remove_all(dir);
    return;
  }
  const auto src = shm / std::format("gtopt_fio_exdev_{}", ::getpid());
  std::ofstream(src) << "data";
  const auto rc = platform::replace_file(src, dir / "target");
  CHECK(rc.value() == EXDEV);
  CHECK(test::fi_slurp(src) == "data");
  CHECK_FALSE(fs::exists(dir / "target"));
  fs::remove(src, ec);
  fs::remove_all(dir);
}

TEST_CASE("fio: writes under a file-size cap (spawned)")  // NOLINT
{
  const char* const where = std::getenv(fio_t_env);
  if (where == nullptr || *where == '\0') {
    return;
  }
  const fs::path dir {where};
  REQUIRE(test::fi_limit_file_size(8192));
  const std::string big(64UZ * 1024UZ, 'x');
  unsigned code = 0U;
  // mid-file: the write crossing the cap is cut short, the next is EFBIG
  if (auto r = fio::write_output_atomic(dir / "out.csv", fio_t_text(big)); r) {
    code |= 1U;
  } else if (r.error().errnum != EFBIG) {
    code |= 2U;
  }
  if (auto r = fio::write_atomic(dir / "state.json", big); r) {
    code |= 4U;
  } else if (r.error().errnum != EFBIG) {
    code |= 8U;
  }
  // Parquet: the cap cuts the data pages or the footer
  if (auto r = fio::write_parquet_atomic(
          dir / "cuts.parquet", *fio_t_table(20000), nullptr, nullptr);
      r)
  {
    code |= 16U;
  }
  // below the cap everything still works
  if (!fio::write_output_atomic(dir / "small.csv", fio_t_text("ok\n"))) {
    code |= 32U;
  }
  std::ofstream(dir / "result") << code;
}

TEST_CASE(
    "fio: real EFBIG mid-file and at the footer keeps old files")  // NOLINT
{
  const auto dir = test::unique_test_dir("fio_fsize");
  REQUIRE(fio::write_output_atomic(dir / "out.csv", fio_t_text("old\n")));
  REQUIRE(fio::write_atomic(dir / "state.json", "old"));
  REQUIRE(fio::write_parquet_atomic(
      dir / "cuts.parquet", *fio_t_table(10), {}, {}));
  const auto old_cuts = test::fi_slurp(dir / "cuts.parquet");
  const auto status =
      test::spawn_test_body(fio_t_body, fio_t_env, dir.string(), dir / "log");
  CAPTURE(test::fi_slurp(dir / "log"));
  REQUIRE(test::fi_exited_ok(status));
  CHECK(test::fi_slurp(dir / "result") == "0");
  CHECK(test::fi_slurp(dir / "out.csv") == "old\n");
  CHECK(test::fi_slurp(dir / "state.json") == "old");
  CHECK(test::fi_slurp(dir / "cuts.parquet") == old_cuts);
  CHECK(test::fi_slurp(dir / "small.csv") == "ok\n");
  CHECK(test::fi_tmp_leftovers(dir) == 0);
  fs::remove_all(dir);
}

TEST_CASE("fio: output_fsync / output_preflight options round-trip")  // NOLINT
{
  const auto unset =
      daw::json::from_json<PlanningOptions>(std::string_view {"{}"});
  const PlanningOptionsLP dflt {unset};
  CHECK(dflt.output_fsync() == OutputFsync::critical);
  CHECK(dflt.output_preflight());
  CHECK(dflt.output_min_free_mb() == 1024);

  const auto set = daw::json::from_json<PlanningOptions>(
      std::string_view {R"({"output_fsync": "all", "output_preflight": false,)"
                        R"( "output_min_free_mb": 0})"});
  const PlanningOptionsLP lp {set};
  CHECK(lp.output_fsync() == OutputFsync::all);
  CHECK_FALSE(lp.output_preflight());
  CHECK(lp.output_min_free_mb() == 0);
  const std::string round = daw::json::to_json(set);
  CHECK(round.contains(R"("output_fsync":"all")"));
  CHECK(round.contains(R"("output_preflight":false)"));
}

TEST_CASE("fio: replacing a private file keeps it private")  // NOLINT
{
  // atomic_private_write hands its writer a 0600 temporary; a writer that
  // itself commits atomically (save_cuts_parquet) must not replace it by a
  // umask-mode file (the sealed cut hand-off refused it).
  const auto dir = test::unique_test_dir("fio_private_mode");
  const auto mode_of = [](const fs::path& p)
  {
    struct stat st {};
    REQUIRE(::stat(p.c_str(), &st) == 0);
    return st.st_mode & 07777U;
  };
  const auto priv = dir / "private.json";
  const auto shared = dir / "shared.json";
  std::ofstream(priv) << "old";
  std::ofstream(shared) << "old";
  ::chmod(priv.c_str(), 0600);
  ::chmod(shared.c_str(), 0644);

  REQUIRE(fio::write_atomic(priv, "new"));
  CHECK(mode_of(priv) == 0600U);
  CHECK(test::fi_slurp(priv) == "new");

  const auto table = fio_t_table(10);
  const auto pq = dir / "cuts.parquet";
  std::ofstream(pq) << "old";
  ::chmod(pq.c_str(), 0600);
  REQUIRE(fio::write_parquet_atomic(pq, *table, nullptr, nullptr));
  CHECK(mode_of(pq) == 0600U);

  // a shared file gets the normal umask mode: never tightened to 0600
  const mode_t mask = ::umask(0);
  std::ignore = ::umask(mask);
  REQUIRE(fio::write_atomic(shared, "new"));
  CHECK(mode_of(shared) == (0666U & ~static_cast<unsigned>(mask)));
  fs::remove_all(dir);
}

namespace
{

[[nodiscard]] std::string fio_t_slurp(const fs::path& path)
{
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void fio_t_spit(const fs::path& path, std::string_view bytes)
{
  REQUIRE(fio::write_atomic(path, bytes));
}

}  // namespace

TEST_CASE("fio read_file_decompressed: round trip of every codec")  // NOLINT
{
  const auto dir = test::unique_test_dir("fio_read_decompressed");
  // Bigger than one 1 MiB chunk, so the decoders loop.
  std::string text;
  for (int i = 0; text.size() < (std::size_t {3} << 20U); ++i) {
    text += std::format("row {} value {}\n", i, i * 7);
  }
  const auto plain = dir / "a.txt";
  fio_t_spit(plain, text);

  for (const auto codec :
       {fio::FileCodec::none, fio::FileCodec::zstd, fio::FileCodec::gzip})
  {
    CAPTURE(fio::codec_extension(codec));
    const auto packed =
        dir / std::format("b.txt{}", fio::codec_extension(codec));
    REQUIRE(fio::compress_file_atomic(plain, packed, codec));
    const auto got = fio::read_file_decompressed(packed, codec);
    REQUIRE(got.has_value());
    CHECK(got.value_or("") == text);
  }

  SUBCASE("an empty plain file is an empty text")
  {
    fio_t_spit(dir / "empty", "");
    const auto got =
        fio::read_file_decompressed(dir / "empty", fio::FileCodec::none);
    CHECK((got && got->empty()));
  }

  fs::remove_all(dir);
}

TEST_CASE(
    "fio read_file_decompressed: the decompressed size is capped")  // NOLINT
{
  // A highly compressible text: a small packed file expanding past the
  // cap must fail with a read error naming it, never return the text.
  const auto dir = test::unique_test_dir("fio_read_decompressed_cap");
  const std::string text(std::size_t {4} << 20U, 'a');  // 4 MiB
  const auto plain = dir / "big.txt";
  fio_t_spit(plain, text);
  constexpr std::uint64_t cap = std::uint64_t {1} << 20U;  // 1 MiB

  for (const auto codec :
       {fio::FileCodec::none, fio::FileCodec::zstd, fio::FileCodec::gzip})
  {
    CAPTURE(fio::codec_extension(codec));
    const auto packed =
        dir / std::format("big.txt{}", fio::codec_extension(codec));
    REQUIRE(fio::compress_file_atomic(plain, packed, codec));
    if (codec != fio::FileCodec::none) {
      // The packed file is far below the cap: only the expansion trips it.
      CHECK(fs::file_size(packed) < cap);
    }
    const auto got = fio::read_file_decompressed(packed, codec, cap);
    REQUIRE_FALSE(got.has_value());
    CHECK(got.error().op == fio::FileOp::read);
    CHECK(got.error().detail.contains("cap"));
    // The same file under a cap above its size, and with no cap, reads.
    CHECK(fio::read_file_decompressed(packed, codec, std::uint64_t {8} << 20U)
              .value_or("")
          == text);
    CHECK(fio::read_file_decompressed(packed, codec, std::nullopt).value_or("")
          == text);
  }
  // The default is the gtopt input cap (8 GiB), not "unlimited".
  CHECK(fio::k_default_max_decompressed_bytes == (std::uint64_t {8} << 30U));

  fs::remove_all(dir);
}

TEST_CASE("fio read_file_decompressed: members, truncation, errors")  // NOLINT
{
  const auto dir = test::unique_test_dir("fio_read_decompressed_err");
  const auto one = dir / "one.txt";
  const auto two = dir / "two.txt";
  fio_t_spit(one, "first member\n");
  fio_t_spit(two, "second member\n");

  SUBCASE("concatenated gzip members and zstd frames are read in sequence")
  {
    for (const auto codec : {fio::FileCodec::gzip, fio::FileCodec::zstd}) {
      CAPTURE(fio::codec_extension(codec));
      const auto ext = fio::codec_extension(codec);
      const auto a = dir / std::format("one{}", ext);
      const auto b = dir / std::format("two{}", ext);
      REQUIRE(fio::compress_file_atomic(one, a, codec));
      REQUIRE(fio::compress_file_atomic(two, b, codec));
      const auto both = dir / std::format("both{}", ext);
      fio_t_spit(both, fio_t_slurp(a) + fio_t_slurp(b));
      CHECK(fio::read_file_decompressed(both, codec).value_or("")
            == "first member\nsecond member\n");
    }
  }

  SUBCASE("a truncated stream is a read error, not a short text")
  {
    for (const auto codec : {fio::FileCodec::gzip, fio::FileCodec::zstd}) {
      CAPTURE(fio::codec_extension(codec));
      const auto ext = fio::codec_extension(codec);
      const auto full = dir / std::format("full{}", ext);
      REQUIRE(fio::compress_file_atomic(one, full, codec));
      auto bytes = fio_t_slurp(full);
      bytes.resize(bytes.size() / 2);
      const auto cut = dir / std::format("cut{}", ext);
      fio_t_spit(cut, bytes);
      const auto got = fio::read_file_decompressed(cut, codec);
      REQUIRE_FALSE(got.has_value());
      CHECK(got.error().op == fio::FileOp::read);
      CHECK(got.error().path == cut.string());
      CHECK(got.error().message().contains("cannot read"));
    }
  }

  SUBCASE("corrupt data is a read error")
  {
    const auto bad = dir / "bad.gz";
    fio_t_spit(bad, "this is not gzip data at all");
    const auto gz = fio::read_file_decompressed(bad, fio::FileCodec::gzip);
    REQUIRE_FALSE(gz.has_value());
    CHECK(gz.error().op == fio::FileOp::read);
    CHECK(gz.error().detail.contains("gzip"));
    const auto zs = fio::read_file_decompressed(bad, fio::FileCodec::zstd);
    REQUIRE_FALSE(zs.has_value());
    CHECK(zs.error().detail.contains("zstd"));
  }

  SUBCASE("a missing file is an open error with the errno")
  {
    for (const auto codec :
         {fio::FileCodec::none, fio::FileCodec::zstd, fio::FileCodec::gzip})
    {
      const auto got = fio::read_file_decompressed(dir / "missing.bin", codec);
      REQUIRE_FALSE(got.has_value());
      CHECK(got.error().op == fio::FileOp::open);
      CHECK(got.error().errnum == ENOENT);
      CHECK(got.error().message().contains("cannot open"));
    }
  }

  CHECK(fio::op_name(fio::FileOp::read) == "read");
  fs::remove_all(dir);
}

TEST_CASE("fio: an explicit mode wins over the private-file rule")  // NOLINT
{
  // `fio_keep_private_mode` keeps an existing 0600 file private only when
  // the caller asked for no mode: an explicit mode is applied as given.
  const auto dir = test::unique_test_dir("fio_explicit_mode");
  const auto priv = dir / "private.json";
  std::ofstream(priv) << "old";
  ::chmod(priv.c_str(), 0600);

  REQUIRE(fio::write_atomic(priv,
                            "new",
                            fio::FileClass::critical,
                            AtomicFileOptions {.mode = mode_t {0640}}));
  struct stat st {};
  REQUIRE(::stat(priv.c_str(), &st) == 0);
  CHECK((st.st_mode & 07777U) == 0640U);
  CHECK(test::fi_slurp(priv) == "new");
  fs::remove_all(dir);
}

TEST_CASE("fio: ensure_dir of an empty path is a no-op")  // NOLINT
{
  CHECK(fio::ensure_dir(fs::path {}).has_value());
}
