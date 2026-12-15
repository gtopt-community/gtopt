// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_output_scene_sink.cpp
 * @brief     Invariants of the `per_scene` output layout (OutputSceneSink)
 * @date      2026-12-04
 *
 * - one file per (stream, scene), one row group per phase, phases in
 *   planning order whatever the order the cells finish in;
 * - byte-identical files for every completion order (determinism);
 * - concurrent cells from many threads (one flusher per scene);
 * - cells never marked done are written by `finish()`, in order;
 * - empty phases, late tables, unknown phases, scene-merge expansion;
 * - CSV (plain, zstd, gzip) and Parquet metadata / statistics;
 * - end to end: a solved multi-scene, multi-phase planning written in
 *   both layouts holds the same rows per (stream, scene, phase).
 */

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/csv/api.h>
#include <arrow/io/api.h>
#include <arrow/io/compressed.h>
#include <arrow/util/compression.h>
#include <doctest/doctest.h>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/json/json_options.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/output_scene_sink.hpp>
#include <gtopt/output_write_status.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/scope_exit.hpp>
#include <gtopt/signal_manager.hpp>
#include <gtopt/temp_registry.hpp>
#include <parquet/arrow/reader.h>
#include <parquet/file_reader.h>
#include <parquet/metadata.h>
#include <parquet/statistics.h>

#ifdef __linux__
#  include <sys/resource.h>
#  include <unistd.h>
#endif

#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

/// A long-form cell table with the `phase` column, @p rows rows whose
/// value encodes (scene, phase, row) so order and ownership are checkable.
auto cell_table(Uid scene, Uid phase, int rows) -> ArrowTable
{
  arrow::Int32Builder scen;
  arrow::Int32Builder stage;
  arrow::Int32Builder block;
  arrow::Int32Builder uid;
  arrow::FloatBuilder value;
  arrow::Int32Builder ph;
  for (int r = 0; r < rows; ++r) {
    REQUIRE(scen.Append(scene).ok());
    REQUIRE(stage.Append(phase).ok());
    REQUIRE(block.Append(r).ok());
    REQUIRE(uid.Append(1 + (r % 3)).ok());
    REQUIRE(value.Append(static_cast<float>((scene * 1000) + (phase * 10) + r))
                .ok());
    REQUIRE(ph.Append(phase).ok());
  }
  auto schema = arrow::schema({
      arrow::field("scenario", arrow::int32()),
      arrow::field("stage", arrow::int32()),
      arrow::field("block", arrow::int32()),
      arrow::field("uid", arrow::int32()),
      arrow::field("value", arrow::float32()),
      arrow::field("phase", arrow::int32()),
  });
  return arrow::Table::Make(schema,
                            {
                                *scen.Finish(),
                                *stage.Finish(),
                                *block.Finish(),
                                *uid.Finish(),
                                *value.Finish(),
                                *ph.Finish(),
                            });
}

auto stem_of(const fs::path& root, std::string_view stream, Uid scene)
    -> fs::path
{
  return root / "Generator" / std::format("{}.parquet", stream)
      / std::format("scene={}", scene) / "part";
}

auto csv_stem_of(const fs::path& root, std::string_view stream, Uid scene)
    -> fs::path
{
  return root / "Generator" / std::format("{}_s{}", stream, scene);
}

auto open_parquet(const fs::path& file)
    -> std::unique_ptr<parquet::arrow::FileReader>
{
  auto input = arrow::io::ReadableFile::Open(file.string());
  REQUIRE(input.ok());
  auto reader = parquet::arrow::OpenFile(*input, arrow::default_memory_pool());
  REQUIRE(reader.ok());
  return std::move(*reader);
}

auto read_parquet(const fs::path& file) -> ArrowTable
{
  auto reader = open_parquet(file);
  auto table = reader->ReadTable();
  REQUIRE(table.ok());
  return *table;
}

auto read_csv(const fs::path& file, arrow::Compression::type codec)
    -> ArrowTable
{
  auto raw = arrow::io::ReadableFile::Open(file.string());
  REQUIRE(raw.ok());
  std::shared_ptr<arrow::io::InputStream> input = *raw;
  std::shared_ptr<arrow::util::Codec> keep;
  if (codec != arrow::Compression::UNCOMPRESSED) {
    auto c = arrow::util::Codec::Create(codec);
    REQUIRE(c.ok());
    keep = std::move(*c);
    auto z = arrow::io::CompressedInputStream::Make(keep.get(), *raw);
    REQUIRE(z.ok());
    input = *z;
  }
  auto reader =
      arrow::csv::TableReader::Make(arrow::io::default_io_context(),
                                    input,
                                    arrow::csv::ReadOptions::Defaults(),
                                    arrow::csv::ParseOptions::Defaults(),
                                    arrow::csv::ConvertOptions::Defaults());
  REQUIRE(reader.ok());
  auto table = (*reader)->Read();
  REQUIRE(table.ok());
  return *table;
}

/// int64 view of an integer column (CSV reads infer int64).
auto int_column(const arrow::Table& t, std::string_view name)
    -> std::vector<std::int64_t>
{
  std::vector<std::int64_t> out;
  const auto col = t.GetColumnByName(std::string {name});
  REQUIRE(col != nullptr);
  for (const auto& chunk : col->chunks()) {
    for (int64_t i = 0; i < chunk->length(); ++i) {
      auto s = chunk->GetScalar(i);
      REQUIRE(s.ok());
      auto cast = (*s)->CastTo(arrow::int64());
      REQUIRE(cast.ok());
      out.push_back(std::static_pointer_cast<arrow::Int64Scalar>(*cast)->value);
    }
  }
  return out;
}

auto file_bytes(const fs::path& file) -> std::string
{
  std::ifstream in(file, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

/// Feed @p phases of @p scene to @p sink in @p order (indices into
/// phases), two streams per cell.
void feed(OutputSceneSink& sink,
          const fs::path& root,
          Uid scene,
          const std::vector<Uid>& phases,
          const std::vector<std::size_t>& order,
          int rows = 4)
{
  for (const auto i : order) {
    const auto phase = phases[i];
    sink.add(scene,
             phase,
             {
                 {
                     .stem = stem_of(root, "generation_sol", scene),
                     .table = cell_table(scene, phase, rows),
                 },
                 {
                     .stem = stem_of(root, "generation_cost", scene),
                     .table = cell_table(scene, phase, rows + 1),
                 },
             });
    sink.cell_done(scene, phase);
  }
}

/// Work queue of (scene, phase index) cells for the cap test: workers
/// block on it (test threads, not pool workers).
class OutputSinkTestQueue
{
public:
  void push(std::pair<Uid, std::size_t> cell)
  {
    {
      const std::scoped_lock lock {m_mutex_};
      m_cells_.push_back(cell);
    }
    m_cv_.notify_one();
  }
  void close()
  {
    {
      const std::scoped_lock lock {m_mutex_};
      m_closed_ = true;
    }
    m_cv_.notify_all();
  }
  [[nodiscard]] std::optional<std::pair<Uid, std::size_t>> pop()
  {
    std::unique_lock lock {m_mutex_};
    m_cv_.wait(lock, [this] { return m_closed_ || !m_cells_.empty(); });
    if (m_cells_.empty()) {
      return std::nullopt;
    }
    auto cell = m_cells_.front();
    m_cells_.pop_front();
    return cell;
  }

private:
  std::mutex m_mutex_;
  std::condition_variable m_cv_;
  std::deque<std::pair<Uid, std::size_t>> m_cells_;
  bool m_closed_ {false};
};

}  // namespace

TEST_CASE("OutputSceneSink: phases land in planning order")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("scene_sink_order");
  const std::vector<Uid> phases {1, 2, 3, 4};
  {
    OutputSceneSink sink("parquet", "zstd", phases);
    feed(sink, root, 1, phases, {2, 0, 3, 1});
    const auto st = sink.stats();
    // All four phases arrived: the scene file is already complete.
    CHECK(st.files == 2);
    CHECK(st.row_groups == 8);
    CHECK(st.errors == 0);
    CHECK(st.max_buffered_cells >= 1);
  }
  const auto file =
      fs::path {stem_of(root, "generation_sol", 1).string() + ".parquet"};
  REQUIRE(fs::exists(file));
  auto reader = open_parquet(file);
  CHECK(reader->num_row_groups() == 4);
  const auto table = read_parquet(file);
  CHECK(table->num_rows() == 16);
  const auto ph = int_column(*table, "phase");
  CHECK(std::ranges::is_sorted(ph));
  CHECK(std::set<std::int64_t>(ph.begin(), ph.end()).size() == 4);
  // Each row group is exactly one phase.
  for (int rg = 0; rg < reader->num_row_groups(); ++rg) {
    auto t = reader->ReadRowGroup(rg);
    REQUIRE(t.ok());
    const auto rph = int_column(**t, "phase");
    CHECK(std::ranges::all_of(rph, [&](auto p) { return p == phases[rg]; }));
  }
  gtopt::test::remove_test_path(root);
}

TEST_CASE(
    "OutputSceneSink: bytes are independent of completion order")  // NOLINT
{
  const auto a = gtopt::test::unique_test_dir("scene_sink_det_a");
  const auto b = gtopt::test::unique_test_dir("scene_sink_det_b");
  const std::vector<Uid> phases {3, 5, 7, 9, 11};
  {
    OutputSceneSink sink("parquet", "zstd", phases);
    feed(sink, a, 2, phases, {0, 1, 2, 3, 4});
  }
  {
    OutputSceneSink sink("parquet", "zstd", phases);
    feed(sink, b, 2, phases, {4, 2, 0, 3, 1});
  }
  for (const auto* stream : {"generation_sol", "generation_cost"}) {
    const auto fa = stem_of(a, stream, 2).string() + ".parquet";
    const auto fb = stem_of(b, stream, 2).string() + ".parquet";
    REQUIRE(fs::exists(fa));
    REQUIRE(fs::exists(fb));
    CHECK(file_bytes(fa) == file_bytes(fb));
  }
  gtopt::test::remove_test_path(a);
  gtopt::test::remove_test_path(b);
}

TEST_CASE("OutputSceneSink: concurrent cells from many threads")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("scene_sink_threads");
  constexpr int num_scenes = 6;
  constexpr int num_phases = 24;
  constexpr int num_threads = 8;
  std::vector<Uid> phases(num_phases);
  std::ranges::iota(phases, Uid {1});

  // Every (scene, phase) cell, shuffled, dealt round-robin to threads.
  std::vector<std::pair<Uid, std::size_t>> cells;
  for (Uid s = 1; s <= num_scenes; ++s) {
    for (std::size_t p = 0; p < phases.size(); ++p) {
      cells.emplace_back(s, p);
    }
  }
  // Fixed seed: a reproducible shuffle.
  std::mt19937 rng(12345);  // NOLINT(bugprone-random-generator-seed)
  std::ranges::shuffle(cells, rng);

  OutputSceneSinkStats st;
  {
    OutputSceneSink sink("parquet", "zstd", phases);
    {
      std::vector<std::jthread> workers;
      workers.reserve(num_threads);
      for (int t = 0; t < num_threads; ++t) {
        workers.emplace_back(
            [&, t]
            {
              for (auto i = static_cast<std::size_t>(t); i < cells.size();
                   i += num_threads)
              {
                const auto [scene, p] = cells[i];
                feed(sink, root, scene, phases, {p}, 3);
              }
            });
      }
    }
    sink.finish();
    st = sink.stats();
  }
  CHECK(st.files == 2 * num_scenes);
  CHECK(st.row_groups == 2 * num_scenes * num_phases);
  CHECK(st.errors == 0);

  for (Uid s = 1; s <= num_scenes; ++s) {
    CAPTURE(s);
    const auto file = stem_of(root, "generation_sol", s).string() + ".parquet";
    auto reader = open_parquet(file);
    CHECK(reader->num_row_groups() == num_phases);
    const auto table = read_parquet(file);
    CHECK(table->num_rows() == 3 * num_phases);
    const auto ph = int_column(*table, "phase");
    CHECK(std::ranges::is_sorted(ph));
    const auto sc = int_column(*table, "scenario");
    CHECK(std::ranges::all_of(sc, [&](auto v) { return v == s; }));
  }
  gtopt::test::remove_test_path(root);
}

namespace
{
/// `keep_partial_outputs = true` for the scope (the 
/// behaviour; the default removes an interrupted file).
struct SinkKeepPartialGuard
{
  SinkKeepPartialGuard() { fio::set_keep_partial_outputs(/*keep=*/true); }
  SinkKeepPartialGuard(const SinkKeepPartialGuard&) = delete;
  SinkKeepPartialGuard& operator=(const SinkKeepPartialGuard&) = delete;
  SinkKeepPartialGuard(SinkKeepPartialGuard&&) = delete;
  SinkKeepPartialGuard& operator=(SinkKeepPartialGuard&&) = delete;
  ~SinkKeepPartialGuard() { fio::set_keep_partial_outputs(/*keep=*/false); }
};
}  // namespace

TEST_CASE(
    "OutputSceneSink: finish removes an interrupted file by default")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("scene_sink_finish_rm");
  const std::vector<Uid> phases {1, 2, 3};
  const auto file = stem_of(root, "generation_sol", 1).string() + ".parquet";
  {
    OutputSceneSink sink("parquet", "zstd", phases);
    for (const auto p : phases) {
      sink.add(1,
               p,
               {{
                   .stem = stem_of(root, "generation_sol", 1),
                   .table = cell_table(1, p, 2),
               }});
    }
    sink.cell_done(1, 2);
    sink.finish();
    CHECK(sink.stats().partial_files == 1);
  }
  // no final name, no staging file, nothing tracked: no trace
  CHECK_FALSE(fs::exists(file));
  CHECK_FALSE(fs::exists(staging_path_of(file)));
  CHECK_FALSE(temp_registry::is_tracked(staging_path_of(file)));
  CHECK(std::ranges::contains(partial_outputs(),
                              file + " (incomplete, removed)"));
  fs::remove_all(root);
}

TEST_CASE("OutputSceneSink: finish writes phases never marked done")  // NOLINT
{
  const SinkKeepPartialGuard keep_partial;
  const auto root = gtopt::test::unique_test_dir("scene_sink_finish");
  const std::vector<Uid> phases {1, 2, 3};
  const auto file = stem_of(root, "generation_sol", 1).string() + ".parquet";
  {
    OutputSceneSink sink("parquet", "zstd", phases);
    for (const auto p : phases) {
      sink.add(1,
               p,
               {{
                   .stem = stem_of(root, "generation_sol", 1),
                   .table = cell_table(1, p, 2),
               }});
    }
    // Only phase 2 is done: phase 1 holds everything back.
    sink.cell_done(1, 2);
    CHECK_FALSE(fs::exists(file));
    CHECK(sink.stats().row_groups == 0);
    sink.finish();
    CHECK(sink.stats().row_groups == 3);
    // Idempotent.
    sink.finish();
    CHECK(sink.stats().row_groups == 3);
    // Phases 1 and 3 were forced by finish: the file is closed (readable)
    // but never gets its final name.
    CHECK(sink.stats().partial_files == 1);
  }
  CHECK_FALSE(fs::exists(file));
  const auto staged = staging_path_of(file);
  REQUIRE(fs::exists(staged));
  CHECK(std::ranges::contains(partial_outputs(), staged.string()));
  const auto ph = int_column(*read_parquet(staged), "phase");
  CHECK(ph == std::vector<std::int64_t> {1, 1, 2, 2, 3, 3});
  gtopt::test::remove_test_path(root);
}

TEST_CASE(
    "OutputSceneSink: empty phases, late tables, unknown phases")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("scene_sink_edges");
  const std::vector<Uid> phases {1, 2, 3};
  const auto stem = stem_of(root, "generation_sol", 4);
  const auto file = stem.string() + ".parquet";
  {
    OutputSceneSink sink("parquet", "zstd", phases);
    // Phase 1: a 0-row table opens the file but adds no row group.
    sink.add(4, 1, {{.stem = stem, .table = cell_table(4, 1, 0)}});
    sink.cell_done(4, 1);
    // Open but not complete: only the hidden staging file exists.
    REQUIRE(fs::exists(staging_path_of(file)));
    CHECK_FALSE(fs::exists(file));
    // Phase 2: done without tables (an unsolved / skipped cell).
    sink.cell_done(4, 2);
    sink.cell_done(4, 2);  // idempotent
    // Late tables for a phase already written are dropped.
    sink.add(4, 1, {{.stem = stem, .table = cell_table(4, 1, 5)}});
    // A phase that is not in the planning is ignored.
    sink.add(4, 99, {{.stem = stem, .table = cell_table(4, 99, 5)}});
    sink.cell_done(4, 99);
    sink.add(4, 3, {{.stem = stem, .table = cell_table(4, 3, 2)}});
    sink.cell_done(4, 3);
    const auto st = sink.stats();
    CHECK(st.files == 1);
    CHECK(st.row_groups == 1);
  }
  auto reader = open_parquet(file);
  CHECK(reader->num_row_groups() == 1);
  const auto ph = int_column(*read_parquet(file), "phase");
  CHECK(ph == std::vector<std::int64_t> {3, 3});
  gtopt::test::remove_test_path(root);
}

TEST_CASE("OutputSceneSink: all-empty stream keeps its schema")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("scene_sink_allempty");
  const std::vector<Uid> phases {1, 2};
  const auto stem = stem_of(root, "generation_sol", 1);
  {
    OutputSceneSink sink("parquet", "zstd", phases);
    for (const auto p : phases) {
      sink.add(1, p, {{.stem = stem, .table = cell_table(1, p, 0)}});
      sink.cell_done(1, p);
    }
  }
  const auto table = read_parquet(stem.string() + ".parquet");
  CHECK(table->num_rows() == 0);
  CHECK(table->schema()->GetFieldByName("phase") != nullptr);
  CHECK(table->schema()->GetFieldByName("value")->type()->id()
        == arrow::Type::FLOAT);
  gtopt::test::remove_test_path(root);
}

TEST_CASE(
    "OutputSceneSink: schema change between phases is an error")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("scene_sink_schema");
  const std::vector<Uid> phases {1, 2};
  const auto stem = stem_of(root, "generation_sol", 1);
  OutputSceneSinkStats st;
  {
    OutputSceneSink sink("parquet", "zstd", phases);
    sink.add(1, 1, {{.stem = stem, .table = cell_table(1, 1, 2)}});
    sink.cell_done(1, 1);
    auto other = cell_table(1, 2, 2);
    auto dropped = other->RemoveColumn(5);  // no `phase` column
    REQUIRE(dropped.ok());
    sink.add(1, 2, {{.stem = stem, .table = *dropped}});
    sink.cell_done(1, 2);
    st = sink.stats();
  }
  CHECK(st.errors == 1);
  CHECK(st.row_groups == 1);
  //: the failed stream leaves no file under any name.
  CHECK_FALSE(fs::exists(stem.string() + ".parquet"));
  CHECK_FALSE(fs::exists(staging_path_of(stem.string() + ".parquet")));
  gtopt::test::remove_test_path(root);
}

TEST_CASE(
    "OutputSceneSink: release without drain leaves the backlog to "
    "drain()")  // NOLINT
{
  // PlanningLP releases the probe's sink with drain = false and has a
  // pool task call drain(), so the dispatcher never writes the backlog.
  const auto root = gtopt::test::unique_test_dir("scene_sink_release");
  const std::vector<Uid> phases {1, 2};
  const auto stem = stem_of(root, "generation_sol", 1);
  const auto file = stem.string() + ".parquet";
  {
    OutputSceneSink sink("parquet", "zstd", phases, {}, /*hold=*/true);
    for (const auto p : phases) {
      sink.add(1, p, {{.stem = stem, .table = cell_table(1, p, 2)}});
      sink.cell_done(1, p);
    }
    sink.release(/*drain=*/false);
    CHECK(sink.stats().row_groups == 0);
    CHECK_FALSE(fs::exists(staging_path_of(file)));
    sink.drain();
    CHECK(sink.stats().row_groups == 2);
    CHECK(fs::exists(file));  // both phases written: closed and renamed
  }
  CHECK(int_column(*read_parquet(file), "phase")
        == std::vector<std::int64_t> {1, 1, 2, 2});
  fs::remove_all(root);
}

TEST_CASE(
    "OutputSceneSink: a flush executor writes the same files in "
    "parallel")  // NOLINT
{
  // output_flush_parallel: ready files are handed to the executor (here:
  // one thread per job, joined at the end).  Phases are done out of
  // order; every file must hold every phase in order, exactly as with
  // the serial drain, and `finish` returns only after every job ran.
  // A refusing executor (returns false) writes everything inline.
  const std::vector<Uid> phases {1, 2, 3, 4};
  const std::vector<std::string> streams {
      "generation_sol",
      "cost_sol",
      "flow_sol",
      "level_sol",
      "spill_sol",
  };
  enum class Mode : std::uint8_t
  {
    serial,
    threads,
    refusing,
  };
  const auto run = [&](Mode mode, std::string_view tag)
  {
    const auto root = gtopt::test::unique_test_dir(tag);
    std::mutex jobs_mutex;
    std::vector<std::jthread> jobs;
    OutputSceneSinkStats st;
    {
      OutputSceneSink sink("parquet", "zstd", phases);
      if (mode == Mode::threads) {
        sink.set_flush_executor(
            [&jobs, &jobs_mutex](std::function<void()> job)
            {
              const std::scoped_lock lock {jobs_mutex};
              jobs.emplace_back(std::move(job));
              return true;
            });
      } else if (mode == Mode::refusing) {
        sink.set_flush_executor([](const std::function<void()>&)
                                { return false; });
      }
      for (const auto p : {Uid {3}, Uid {1}, Uid {4}, Uid {2}}) {
        for (const auto s : {Uid {1}, Uid {2}}) {
          std::vector<OutputShard> shards;
          shards.reserve(streams.size());
          for (const auto& name : streams) {
            shards.push_back({
                .stem = stem_of(root, name, s),
                .table = cell_table(s, p, 3),
            });
          }
          sink.add(s, p, std::move(shards));
          sink.cell_done(s, p);
        }
      }
      sink.finish();
      st = sink.stats();
      CHECK(st.row_groups == streams.size() * 2 * phases.size());
      CHECK(st.errors == 0);
    }
    {
      const std::scoped_lock lock {jobs_mutex};
      jobs.clear();  // join
    }
    return std::pair {root, st};
  };
  const auto [ref, ref_st] = run(Mode::serial, "flush_serial");
  CHECK(ref_st.flush_tasks == 0);
  for (const auto mode : {Mode::threads, Mode::refusing}) {
    CAPTURE(static_cast<int>(mode));
    const auto [dir, st] = run(mode, "flush_parallel");
    if (mode == Mode::threads) {
      CHECK(st.flush_tasks > 0);
    } else {
      CHECK(st.flush_tasks == 0);
    }
    CHECK(st.encode_seconds >= 0.0);
    CHECK(st.queue_seconds >= 0.0);
    CHECK(st.max_queue_seconds <= st.queue_seconds + 1e-12);
    for (const auto& name : streams) {
      for (const auto s : {Uid {1}, Uid {2}}) {
        const auto file = stem_of(dir, name, s).string() + ".parquet";
        CAPTURE(file);
        REQUIRE(fs::exists(file));
        CHECK_FALSE(fs::exists(staging_path_of(file)));
        // cell_table(s, p, 3): three rows per phase, one row group per
        // phase -- each phase exactly once, in order.
        CHECK(open_parquet(file)->num_row_groups() == 4);
        const auto table = read_parquet(file);
        CHECK(
            int_column(*table, "phase")
            == std::vector<std::int64_t> {1, 1, 1, 2, 2, 2, 3, 3, 3, 4, 4, 4});
        CHECK(table->Equals(
            *read_parquet(stem_of(ref, name, s).string() + ".parquet")));
      }
    }
    fs::remove_all(dir);
  }
  fs::remove_all(ref);
}

TEST_CASE(
    "OutputSceneSink: merged scene finishes every original scene")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("scene_sink_merge");
  const std::vector<Uid> phases {1, 2};
  {
    // LP scene 1 stands for original scenes 1 and 2.
    OutputSceneSink sink(
        "parquet", "zstd", phases, {{Uid {1}, {Uid {1}, Uid {2}}}});
    for (const auto p : {Uid {2}, Uid {1}}) {
      for (const auto s : {Uid {1}, Uid {2}}) {
        sink.add(s,
                 p,
                 {{
                     .stem = stem_of(root, "generation_sol", s),
                     .table = cell_table(s, p, 1),
                 }});
      }
      sink.cell_done(1, p);
    }
    CHECK(sink.stats().row_groups == 4);
  }
  for (const auto s : {Uid {1}, Uid {2}}) {
    const auto ph = int_column(
        *read_parquet(stem_of(root, "generation_sol", s).string() + ".parquet"),
        "phase");
    CHECK(ph == std::vector<std::int64_t> {1, 2});
  }
  gtopt::test::remove_test_path(root);
}

TEST_CASE(
    "OutputSceneSink: a failed open marks the stream, never reopens")  // NOLINT
{
  // Seam: the stream's directory cannot be created because a regular
  // FILE sits where its parent directory should be.  The first phase's
  // open fails; the blocker is then removed, and the later phases must
  // NOT reopen (and so truncate) the file: the stream stays failed, the
  // failure is recorded for the exit code, the other stream is intact.
  const auto root = gtopt::test::unique_test_dir("scene_sink_openfail");
  const std::vector<Uid> phases {1, 2, 3};
  const auto bad_stem = stem_of(root, "blocked_sol", 1);
  const auto good_stem = stem_of(root, "generation_sol", 1);
  // `.../blocked_sol.parquet` as a FILE: `scene=1/` cannot be made.
  const auto blocker = bad_stem.parent_path().parent_path();
  fs::create_directories(blocker.parent_path());
  {
    std::ofstream {blocker} << "not a directory";
  }
  const auto failures_before = output_write_failure_count();
  OutputSceneSinkStats st;
  {
    OutputSceneSink sink("parquet", "zstd", phases);
    const auto cell = [&](Uid p)
    {
      sink.add(1,
               p,
               {
                   {.stem = bad_stem, .table = cell_table(1, p, 3)},
                   {.stem = good_stem, .table = cell_table(1, p, 2)},
               });
      sink.cell_done(1, p);
    };
    cell(1);
    CHECK(sink.stats().failed_streams == 1);
    // The obstacle is gone: a reopen WOULD succeed now, and must not run.
    fs::remove(blocker);
    cell(2);
    cell(3);
    sink.finish();
    st = sink.stats();
  }
  CHECK(st.errors == 1);
  CHECK(st.failed_streams == 1);
  CHECK(st.dropped_tables == 3);  // the failing table + 2 later phases
  CHECK(st.files == 1);
  CHECK(st.row_groups == 3);
  CHECK(output_write_failure_count() >= failures_before + 1);
  CHECK_FALSE(fs::exists(bad_stem.string() + ".parquet"));
  const auto ph =
      int_column(*read_parquet(good_stem.string() + ".parquet"), "phase");
  CHECK(ph == std::vector<std::int64_t> {1, 1, 2, 2, 3, 3});
  fs::remove_all(root);
}

TEST_CASE(
    "OutputSceneSink: a failed write leaves no file under any name")  // NOLINT
{
  //: phase 1 is written, phase 2's table has another schema
  // (the write fails).  The stream must leave neither a final file (it
  // would look complete) nor its staging file; the other stream of the
  // scene is written in full.
  for (const auto* format : {"parquet", "csv"}) {
    CAPTURE(format);
    const bool parquet = std::string_view {format} == "parquet";
    const auto root = gtopt::test::unique_test_dir("scene_sink_writefail");
    const std::vector<Uid> phases {1, 2, 3};
    const auto bad =
        parquet ? stem_of(root, "bad_sol", 1) : csv_stem_of(root, "bad_sol", 1);
    const auto good = parquet ? stem_of(root, "generation_sol", 1)
                              : csv_stem_of(root, "generation_sol", 1);
    const auto ext =
        parquet ? std::string {".parquet"} : std::string {".csv.zst"};
    const auto failures_before = output_write_failure_count();
    OutputSceneSinkStats st;
    {
      OutputSceneSink sink(format, "zstd", phases);
      for (const auto p : phases) {
        auto table = cell_table(1, p, 2);
        if (p == 2) {
          table = *table->RemoveColumn(0);  // schema change -> write error
        }
        sink.add(1,
                 p,
                 {
                     {.stem = bad, .table = table},
                     {.stem = good, .table = cell_table(1, p, 2)},
                 });
        sink.cell_done(1, p);
      }
      sink.finish();
      st = sink.stats();
    }
    CHECK(st.failed_streams == 1);
    CHECK(st.errors == 1);
    CHECK(output_write_failure_count() >= failures_before + 1);
    CHECK_FALSE(fs::exists(bad.string() + ext));
    CHECK_FALSE(fs::exists(staging_path_of(bad.string() + ext)));
    CHECK(fs::exists(good.string() + ext));
    CHECK_FALSE(fs::exists(staging_path_of(good.string() + ext)));
    fs::remove_all(root);
  }
}

TEST_CASE(
    "OutputSceneSink: a file gets its final name only when closed")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("scene_sink_staging");
  const std::vector<Uid> phases {1, 2};
  const auto stem = stem_of(root, "generation_sol", 1);
  const auto file = fs::path {stem.string() + ".parquet"};
  const auto staged = staging_path_of(file);
  // `.part.parquet.tmp`: hidden, so pyarrow datasets and globs skip it.
  CHECK(staged.parent_path() == file.parent_path());
  CHECK(staged.filename().string() == ".part.parquet.tmp");
  {
    OutputSceneSink sink("parquet", "zstd", phases);
    sink.add(1, 1, {{.stem = stem, .table = cell_table(1, 1, 2)}});
    sink.cell_done(1, 1);
    CHECK(fs::exists(staged));
    CHECK_FALSE(fs::exists(file));
    sink.add(1, 2, {{.stem = stem, .table = cell_table(1, 2, 2)}});
    sink.cell_done(1, 2);  // last phase: closed and renamed
    CHECK(fs::exists(file));
    CHECK_FALSE(fs::exists(staged));
  }
  CHECK(read_parquet(file)->num_rows() == 4);
  for (const auto& e : fs::recursive_directory_iterator(root)) {
    CHECK_FALSE(e.path().filename().string().ends_with(".tmp"));
  }
  fs::remove_all(root);
}

TEST_CASE(
    "write_output_table: staged per_phase file, no partial left")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("staged_per_phase");
  const auto stem = root / "Generator" / "generation_sol_s1_p1";
  SUBCASE("success: final name only")
  {
    for (const auto* format : {"parquet", "csv"}) {
      CAPTURE(format);
      REQUIRE(
          write_output_table(format, stem, cell_table(1, 1, 3), "zstd").ok());
    }
    CHECK(fs::exists(stem.string() + ".parquet"));
    CHECK(fs::exists(stem.string() + ".csv.zst"));
    for (const auto& e : fs::recursive_directory_iterator(root)) {
      CHECK_FALSE(e.path().filename().string().ends_with(".tmp"));
    }
  }
  SUBCASE("the final name cannot be taken: error, staging file deleted")
  {
    // A directory sits on the final name: the rename fails after a full
    // write.  The error is returned and nothing partial stays behind.
    fs::create_directories(stem.string() + ".parquet");
    const auto st =
        write_output_table("parquet", stem, cell_table(1, 1, 3), "zstd");
    CHECK_FALSE(st.ok());
    CHECK(fs::is_directory(stem.string() + ".parquet"));
    CHECK_FALSE(fs::exists(staging_path_of(stem.string() + ".parquet")));
  }
  fs::remove_all(root);
}

TEST_CASE("OutputSceneSink: parquet metadata and statistics")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("scene_sink_meta");
  const std::vector<Uid> phases {1, 2};
  {
    OutputSceneSink sink("parquet", "zstd", phases);
    feed(sink, root, 1, phases, {0, 1});
  }
  const auto file = stem_of(root, "generation_sol", 1).string() + ".parquet";
  const auto reader = parquet::ParquetFileReader::OpenFile(file);
  const auto md = reader->metadata();
  REQUIRE(md->key_value_metadata() != nullptr);
  auto layout = md->key_value_metadata()->Get("gtopt.output_partition");
  REQUIRE(layout.ok());
  CHECK(*layout == "per_scene");
  REQUIRE(md->num_row_groups() == 2);
  const auto* const schema = md->schema();
  const int phase_idx = schema->ColumnIndex("phase");
  const int value_idx = schema->ColumnIndex("value");
  REQUIRE(phase_idx >= 0);
  for (int rg = 0; rg < 2; ++rg) {
    const auto rgm = md->RowGroup(rg);
    const auto pstats = rgm->ColumnChunk(phase_idx)->statistics();
    REQUIRE(pstats != nullptr);
    REQUIRE(pstats->HasMinMax());
    const auto typed =
        std::static_pointer_cast<parquet::Int32Statistics>(pstats);
    CHECK(typed->min() == phases[static_cast<std::size_t>(rg)]);
    CHECK(typed->max() == phases[static_cast<std::size_t>(rg)]);
    // The value column keeps no statistics (as in per_phase files).
    const auto vstats = rgm->ColumnChunk(value_idx)->statistics();
    CHECK((vstats == nullptr || !vstats->HasMinMax()));
  }
  gtopt::test::remove_test_path(root);
}

TEST_CASE("OutputSceneSink: CSV plain, zstd and gzip")  // NOLINT
{
  struct Case
  {
    const char* codec;
    const char* ext;
    arrow::Compression::type type;
  };
  for (const auto& c :
       {
           Case {
               .codec = "uncompressed",
               .ext = ".csv",
               .type = arrow::Compression::UNCOMPRESSED,
           },
           Case {
               .codec = "zstd",
               .ext = ".csv.zst",
               .type = arrow::Compression::ZSTD,
           },
           Case {
               .codec = "gzip",
               .ext = ".csv.gz",
               .type = arrow::Compression::GZIP,
           },
       })
  {
    CAPTURE(c.codec);
    const auto root = gtopt::test::unique_test_dir("scene_sink_csv");
    const std::vector<Uid> phases {1, 2, 3};
    const auto stem = csv_stem_of(root, "generation_sol", 1);
    {
      OutputSceneSink sink("csv", c.codec, phases);
      for (const auto p : {Uid {3}, Uid {1}, Uid {2}}) {
        sink.add(1, p, {{.stem = stem, .table = cell_table(1, p, 2)}});
        sink.cell_done(1, p);
      }
    }
    const auto file = stem.string() + c.ext;
    REQUIRE(fs::exists(file));
    const auto table = read_csv(file, c.type);
    CHECK(table->num_rows() == 6);
    CHECK(table->num_columns() == 6);
    CHECK(int_column(*table, "phase")
          == std::vector<std::int64_t> {1, 1, 2, 2, 3, 3});
    gtopt::test::remove_test_path(root);
  }
}

TEST_CASE("OutputSceneSink: pending cells never exceed the cap")  // NOLINT
{
  // A dispatcher thread (never a worker) feeds cells scene-major through
  // `wait_for_room(cap)` + `begin_cell`; workers take them from a queue
  // in any order (shuffled delays) and never wait.  The pending count —
  // dispatched and not yet fully written — never exceeds the cap, and
  // the files come out complete and in phase order.
  const auto root = gtopt::test::unique_test_dir("scene_sink_cap");
  constexpr int num_scenes = 3;
  constexpr int num_phases = 20;
  constexpr std::size_t cap = 5;
  constexpr int num_workers = 4;
  std::vector<Uid> phases(num_phases);
  std::ranges::iota(phases, Uid {1});

  OutputSinkTestQueue queue;
  OutputSceneSinkStats st;
  std::size_t worst_pending = 0;
  {
    OutputSceneSink sink("parquet", "zstd", phases);
    {
      std::vector<std::jthread> workers;
      workers.reserve(num_workers);
      for (int w = 0; w < num_workers; ++w) {
        workers.emplace_back(
            [&, w]
            {
              // Fixed seed per worker: reproducible delays.
              std::mt19937 rng(static_cast<unsigned>(  // NOLINT
                  1000 + w));
              std::uniform_int_distribution<int> delay(0, 3);
              while (auto cell = queue.pop()) {
                std::this_thread::sleep_for(
                    std::chrono::milliseconds(delay(rng)));
                feed(sink, root, cell->first, phases, {cell->second}, 2);
                if (sink.pending_cells() >= cap) {
                  sink.drain();
                }
              }
            });
      }
      for (Uid s = 1; s <= num_scenes; ++s) {
        for (std::size_t p = 0; p < phases.size(); ++p) {
          sink.wait_for_room(cap);
          sink.begin_cell(s, phases[p]);
          worst_pending = std::max(worst_pending, sink.pending_cells());
          queue.push({s, p});
        }
      }
      queue.close();
    }
    sink.finish();
    st = sink.stats();
  }
  CHECK(worst_pending <= cap);
  CHECK(st.max_pending_cells <= cap);
  CHECK(st.max_buffered_cells <= cap);
  CHECK(st.errors == 0);
  CHECK(st.row_groups == 2U * num_scenes * num_phases);
  for (Uid s = 1; s <= num_scenes; ++s) {
    CAPTURE(s);
    const auto ph = int_column(
        *read_parquet(stem_of(root, "generation_sol", s).string() + ".parquet"),
        "phase");
    CHECK(ph.size() == 2U * num_phases);
    CHECK(std::ranges::is_sorted(ph));
  }
  fs::remove_all(root);
}

TEST_CASE(
    "OutputSceneSink: one scene, many phases: streams written in "
    "parallel, each in phase order")  // NOLINT
{
  // Ordering is per FILE, not per scene: while one thread writes stream A
  // of the only scene, another thread writes stream B.  The observer of
  // the first write of A waits (bounded) until a write of another file
  // starts; with one writer per scene that never happens and the check
  // fails after the timeout.
  const auto root = gtopt::test::unique_test_dir("scene_sink_par");
  constexpr int num_phases = 30;
  std::vector<Uid> phases(num_phases);
  std::ranges::iota(phases, Uid {1});
  const auto stem_a = stem_of(root, "a_sol", 1);
  const auto stem_b = stem_of(root, "b_sol", 1);

  std::mutex mtx;
  std::condition_variable cv;
  bool a_started = false;
  bool b_started = false;
  bool first_a = true;
  bool overlapped = false;

  OutputSceneSinkStats st;
  {
    // Held: queue every phase first, then let two threads drain.
    OutputSceneSink sink("parquet", "zstd", phases, {}, /*hold=*/true);
    sink.set_write_observer(
        [&](std::string_view file)
        {
          std::unique_lock lock {mtx};
          if (file.contains("b_sol")) {
            b_started = true;
            cv.notify_all();
            return;
          }
          if (first_a) {
            first_a = false;
            a_started = true;
            cv.notify_all();
            overlapped = cv.wait_for(
                lock, std::chrono::seconds(10), [&] { return b_started; });
          }
        });
    for (const auto p : phases) {
      sink.add(1,
               p,
               {
                   {.stem = stem_a, .table = cell_table(1, p, 3)},
                   {.stem = stem_b, .table = cell_table(1, p, 3)},
               });
      sink.cell_done(1, p);
    }
    CHECK(sink.max_streams_per_scene() == 2);
    CHECK(sink.stats().row_groups == 0);  // held: nothing written yet
    {
      // t1 releases and starts on stream a (first in order); t2 drains
      // once a is being written: it must take stream b.
      std::jthread t1 {[&] { sink.release(); }};
      std::jthread t2 {[&]
                       {
                         {
                           std::unique_lock lock {mtx};
                           cv.wait_for(lock,
                                       std::chrono::seconds(10),
                                       [&] { return a_started; });
                         }
                         sink.drain();
                       }};
    }
    sink.finish();
    st = sink.stats();
  }
  CHECK(overlapped);
  CHECK(st.max_parallel_writes >= 2);
  CHECK(st.row_groups == 2U * num_phases);
  for (const auto& stem : {stem_a, stem_b}) {
    auto reader = open_parquet(stem.string() + ".parquet");
    CHECK(reader->num_row_groups() == num_phases);
    const auto ph =
        int_column(*read_parquet(stem.string() + ".parquet"), "phase");
    CHECK(std::ranges::is_sorted(ph));
  }
  fs::remove_all(root);
}

TEST_CASE("OutputSceneSink: hold, discard and the stream count")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("scene_sink_hold");
  const std::vector<Uid> phases {1, 2};
  const auto stem = stem_of(root, "generation_sol", 1);
  OutputSceneSinkStats st;
  {
    OutputSceneSink sink("parquet", "zstd", phases, {}, /*hold=*/true);
    sink.begin_cell(1, 1);
    CHECK(sink.pending_cells() == 1);
    sink.add(1, 1, {{.stem = stem, .table = cell_table(1, 1, 2)}});
    sink.cell_done(1, 1);
    sink.drain();  // no-op while held
    CHECK(sink.max_streams_per_scene() == 1);
    CHECK_FALSE(fs::exists(stem.string() + ".parquet"));
    // The per_phase fallback: drop everything, open nothing.
    sink.discard();
    CHECK(sink.pending_cells() == 0);
    sink.wait_for_room(1);  // returns at once after discard
    // Nothing more is accepted / written after discard.
    sink.add(1, 2, {{.stem = stem, .table = cell_table(1, 2, 2)}});
    sink.cell_done(1, 2);
    sink.finish();
    st = sink.stats();
  }
  CHECK_FALSE(fs::exists(stem.string() + ".parquet"));
  CHECK(st.files == 0);
  CHECK(st.row_groups == 0);
  CHECK(st.dropped_tables >= 2);
  fs::remove_all(root);
}

TEST_CASE("per_scene_probe_cells: first and last cell with output")  // NOLINT
{
  //. Cells are scene-major, 3 phases per scene.
  const auto probes = [](const std::vector<std::uint8_t>& skipped)
  { return per_scene_probe_cells(skipped, 3); };
  CHECK(probes({0, 0, 0, 0, 0, 0}) == std::vector<std::size_t> {0, 2});
  // A skipped first cell is never the probe; the last phase is.
  CHECK(probes({1, 0, 0, 0, 0, 0}) == std::vector<std::size_t> {1, 2});
  // Skipped last phase: the last cell WITH output of that scene.
  CHECK(probes({0, 0, 1, 0, 0, 0}) == std::vector<std::size_t> {0, 1});
  // A whole skipped scene: the probes move to the next one.
  CHECK(probes({1, 1, 1, 0, 1, 0}) == std::vector<std::size_t> {3, 5});
  // One cell with output in its scene: one probe.
  CHECK(probes({1, 0, 1, 1, 1, 1}) == std::vector<std::size_t> {1});
  CHECK(probes({1, 1, 1}).empty());
  CHECK(per_scene_probe_cells({}, 3).empty());
  // One phase: the first cell only.
  const std::vector<std::uint8_t> one {0, 0};
  CHECK(per_scene_probe_cells(one, 1) == std::vector<std::size_t> {0});
}

TEST_CASE("per_scene_fd_budget: margin, cap and scene merge")  // NOLINT
{
  // 40 streams -> 40 + 10 + 8 = 58 per scene.
  const auto plain = per_scene_fd_budget(40, 18, 4, 1);
  CHECK(plain.streams_budget == 58);
  CHECK(plain.open_scenes == 5);  // cap + 1
  CHECK(plain.needed == (std::uint64_t {58} * 5) + per_scene_reserved_fds);
  // Fewer scenes than the cap allows: every scene.
  CHECK(per_scene_fd_budget(40, 3, 4, 1).open_scenes == 3);
  // A merge of 3 original scenes per LP scene: (cap + 1) x 3, capped at
  // the original scene count.
  CHECK(per_scene_fd_budget(40, 30, 4, 3).open_scenes == 15);
  CHECK(per_scene_fd_budget(40, 12, 4, 3).open_scenes == 12);
  // No stream: only the reserve.
  CHECK(per_scene_fd_budget(0, 5, 4, 1).needed
        == (std::uint64_t {8} * 5) + per_scene_reserved_fds);
}

TEST_CASE(
    "OutputSceneSink: the last-phase probe sees streams the first "
    "lacks")  // NOLINT
{
  //: the stream count is the max over the probes, so a
  // stream written only from a later phase is budgeted.
  const auto root = gtopt::test::unique_test_dir("scene_sink_probe");
  const std::vector<Uid> phases {1, 2, 3};
  OutputSceneSink sink("parquet", "zstd", phases, {}, /*hold=*/true);
  sink.begin_cell(1, 1);
  sink.add(1,
           1,
           {{.stem = stem_of(root, "a_sol", 1), .table = cell_table(1, 1, 2)}});
  sink.cell_done(1, 1);
  CHECK(sink.max_streams_per_scene() == 1);
  sink.begin_cell(1, 3);
  sink.add(
      1,
      3,
      {
          {.stem = stem_of(root, "a_sol", 1), .table = cell_table(1, 3, 2)},
          {.stem = stem_of(root, "b_sol", 1), .table = cell_table(1, 3, 2)},
      });
  sink.cell_done(1, 3);
  CHECK(sink.max_streams_per_scene() == 2);
  CHECK(sink.pending_cells() == 2);
  sink.discard();
  fs::remove_all(root);
}

namespace
{

/// Solve @p planning and write it with @p layout into a fresh directory.
auto solve_and_write(Planning planning,
                     OutputPartition layout,
                     DataFormat format,
                     std::string_view tag) -> fs::path
{
  const auto dir = gtopt::test::unique_test_dir(tag);
  planning.options.output_directory = dir.string();
  planning.options.output_format = format;
  planning.options.output_partition = layout;
  PlanningLP planning_lp(std::move(planning));
  REQUIRE(planning_lp.resolve().has_value());
  planning_lp.write_out();
  return dir;
}

/// Every per_phase Parquet leaf: (stream dir rel path, scene, phase) ->
/// file.
auto per_phase_leaves(const fs::path& root)
    -> std::map<std::tuple<std::string, std::string, std::string>, fs::path>
{
  std::map<std::tuple<std::string, std::string, std::string>, fs::path> out;
  for (const auto& e : fs::recursive_directory_iterator(root)) {
    if (!e.is_regular_file() || e.path().filename() != "part.parquet") {
      continue;
    }
    const auto phase_dir = e.path().parent_path();
    const auto scene_dir = phase_dir.parent_path();
    const auto stream_dir = scene_dir.parent_path();
    out.emplace(std::tuple {fs::relative(stream_dir, root).string(),
                            scene_dir.filename().string(),
                            phase_dir.filename().string()},
                e.path());
  }
  return out;
}

/// True when the CSV stem @p stem ends in a per_scene `_s<S>`.
auto per_scene_csv_suffix(std::string_view stem) -> bool
{
  const auto sc = stem.rfind("_s");
  return sc != std::string_view::npos && sc + 2 < stem.size()
      && std::ranges::all_of(stem.substr(sc + 2),
                             [](char c) { return c >= '0' && c <= '9'; });
}

/// True when the CSV stem @p stem ends in a per_phase `_s<S>_p<P>`.
auto per_phase_csv_suffix(std::string_view stem) -> bool
{
  const auto digits = [](std::string_view d)
  {
    return !d.empty()
        && std::ranges::all_of(d, [](char c) { return c >= '0' && c <= '9'; });
  };
  const auto p = stem.rfind("_p");
  if (p == std::string_view::npos || !digits(stem.substr(p + 2))) {
    return false;
  }
  const auto sc = stem.substr(0, p).rfind("_s");
  return sc != std::string_view::npos
      && digits(stem.substr(sc + 2, p - sc - 2));
}

}  // namespace

TEST_CASE("output_partition per_scene: same rows as per_phase")  // NOLINT
{
  const auto old_dir = solve_and_write(make_2scene_3phase_hydro_planning(),
                                       OutputPartition::per_phase,
                                       DataFormat::parquet,
                                       "layout_e2e_phase");
  const auto new_dir = solve_and_write(make_2scene_3phase_hydro_planning(),
                                       OutputPartition::per_scene,
                                       DataFormat::parquet,
                                       "layout_e2e_scene");

  const auto leaves = per_phase_leaves(old_dir);
  REQUIRE_FALSE(leaves.empty());

  // per_scene: no phase directories at all, one file per (stream, scene).
  std::set<std::pair<std::string, std::string>> old_streams;
  for (const auto& [key, path] : leaves) {
    old_streams.emplace(std::get<0>(key), std::get<1>(key));
  }
  std::size_t new_files = 0;
  for (const auto& e : fs::recursive_directory_iterator(new_dir)) {
    if (e.is_directory()) {
      CHECK_FALSE(e.path().filename().string().starts_with("phase="));
    }
    if (e.is_regular_file() && e.path().filename() == "part.parquet") {
      ++new_files;
    }
  }
  CHECK(new_files == old_streams.size());
  CHECK(new_files < leaves.size());

  // Row-for-row identity per (stream, scene, phase), in writer order.
  for (const auto& [key, old_file] : leaves) {
    const auto& [stream, scene, phase] = key;
    CAPTURE(stream);
    CAPTURE(scene);
    CAPTURE(phase);
    const auto new_file = new_dir / stream / scene / "part.parquet";
    REQUIRE(fs::exists(new_file));
    const auto old_t = read_parquet(old_file);
    const auto new_t = read_parquet(new_file);
    const auto phase_uid =
        std::stoll(phase.substr(std::string {"phase="}.size()));
    const auto ph = int_column(*new_t, "phase");
    std::vector<int64_t> rows;
    for (std::size_t i = 0; i < ph.size(); ++i) {
      if (ph[i] == phase_uid) {
        rows.push_back(static_cast<int64_t>(i));
      }
    }
    REQUIRE(static_cast<int64_t>(rows.size()) == old_t->num_rows());
    if (rows.empty()) {
      continue;
    }
    // The phase's rows are contiguous (one row group).
    CHECK(rows.back() - rows.front() + 1 == static_cast<int64_t>(rows.size()));
    const auto slice = new_t->Slice(rows.front(), old_t->num_rows());
    auto without_phase = slice->RemoveColumn(slice->num_columns() - 1);
    REQUIRE(without_phase.ok());
    auto combined_new = (*without_phase)->CombineChunks();
    auto combined_old = old_t->CombineChunks();
    REQUIRE(combined_new.ok());
    REQUIRE(combined_old.ok());
    CHECK((*combined_new)->Equals(**combined_old));
  }
  gtopt::test::remove_test_path(old_dir);
  gtopt::test::remove_test_path(new_dir);
}

TEST_CASE(
    "output_partition per_scene: CSV shards drop the phase suffix")  // NOLINT
{
  const auto dir = solve_and_write(make_2scene_3phase_hydro_planning(),
                                   OutputPartition::per_scene,
                                   DataFormat::csv,
                                   "layout_e2e_csv");
  std::size_t shards = 0;
  for (const auto& e : fs::recursive_directory_iterator(dir)) {
    const auto name = e.path().filename().string();
    if (!e.is_regular_file() || !name.contains(".csv")) {
      continue;
    }
    if (e.path().parent_path().filename() == "logs") {
      continue;
    }
    if (name == "solution.csv") {
      continue;
    }
    CHECK_FALSE(name.contains("_p"));
    ++shards;
  }
  CHECK(shards > 0);
  gtopt::test::remove_test_path(dir);
}

#ifdef __linux__
TEST_CASE(
    "output_partition per_scene: a real EMFILE fails streams, never a "
    "partial file")  // NOLINT
{
  // The open-file budget passes (the soft limit is high enough), so no
  // fallback; then every free descriptor but 4 is taken by /dev/null
  // just before the write-out.  Stream opens fail with EMFILE: each is
  // recorded (exit code 7 in the runner), and every file that does get
  // its final name is complete -- equal to a run without the shortage.
  const auto ref = solve_and_write(make_2scene_3phase_hydro_planning(),
                                   OutputPartition::per_scene,
                                   DataFormat::parquet,
                                   "layout_emfile_ref");
  rlimit saved {};
  REQUIRE(::getrlimit(RLIMIT_NOFILE, &saved) == 0);
  std::size_t open_now = 0;
  for ([[maybe_unused]] const auto& e : fs::directory_iterator("/proc/self/fd"))
  {
    ++open_now;
  }
  // The soft limit is SET (raised or lowered) to the descriptors in use
  // + 2000: enough for the per_scene budget, small enough to fill.  The
  // default soft limit of a shell (1024) may be below that.
  rlimit low = saved;
  low.rlim_cur = static_cast<rlim_t>(open_now + 2000);
  if (saved.rlim_max != RLIM_INFINITY && low.rlim_cur > saved.rlim_max) {
    MESSAGE("hard open-file limit " << saved.rlim_max << " too low: skipped");
    return;
  }
  REQUIRE(::setrlimit(RLIMIT_NOFILE, &low) == 0);
  const ScopeExit restore {[&saved] noexcept
                           { (void)::setrlimit(RLIMIT_NOFILE, &saved); }};
  auto planning = make_2scene_3phase_hydro_planning();
  const auto dir = gtopt::test::unique_test_dir("layout_emfile");
  planning.options.output_directory = dir.string();
  planning.options.output_format = DataFormat::parquet;
  planning.options.output_partition = OutputPartition::per_scene;
  PlanningLP planning_lp(std::move(planning));
  REQUIRE(planning_lp.resolve().has_value());
  const auto failures_before = output_write_failure_count();
  std::vector<int> dummies;
  {
    const ScopeExit close_all {[&dummies] noexcept
                               {
                                 for (const int fd : dummies) {
                                   ::close(fd);
                                 }
                               }};
    // dup(2) of stderr (always open in a test) until the table is full
    // (EMFILE); no stream of our own to own and close.
    for (;;) {
      const int fd = ::dup(STDERR_FILENO);
      if (fd < 0) {
        break;
      }
      dummies.push_back(fd);
    }
    for (int i = 0; i < 4 && !dummies.empty(); ++i) {
      ::close(dummies.back());
      dummies.pop_back();
    }
    planning_lp.write_out();
  }
  CHECK(planning_lp.output_partition_effective() == OutputPartition::per_scene);
  const auto failures = output_write_failure_count() - failures_before;
  std::size_t complete = 0;
  for (const auto& e : fs::recursive_directory_iterator(dir)) {
    const auto name = e.path().filename().string();
    CHECK_FALSE(name.ends_with(".tmp"));  // failed streams leave nothing
    if (name != "part.parquet") {
      continue;
    }
    const auto twin = ref / fs::relative(e.path(), dir);
    REQUIRE(fs::exists(twin));
    CHECK(read_parquet(e.path())->Equals(*read_parquet(twin)));
    ++complete;
  }
  std::size_t expected = 0;
  for (const auto& e : fs::recursive_directory_iterator(ref)) {
    if (e.path().filename() == "part.parquet") {
      ++expected;
    }
  }
  MESSAGE("complete files under EMFILE: " << complete << " of " << expected
                                          << ", failures " << failures);
  // How many streams hit EMFILE depends on how the writer threads
  // overlap: 4 free descriptors are enough when the writes happen to
  // run one after another (a loaded host), and then every file is
  // written.  The invariant is "all or recorded": a missing file is
  // always counted as a failure, never silently dropped.
  CHECK(expected > 0);
  CHECK(complete <= expected);
  CHECK((failures > 0 || complete == expected));
  fs::remove_all(dir);
  fs::remove_all(ref);
}

TEST_CASE(
    "output_partition per_scene: falls back to per_phase under a low "
    "open-file limit")  // NOLINT
{
  // The soft open-file limit is lowered (in this process, restored at
  // the end) below what per_scene needs (streams x scenes + 256 kept
  // free), but well above what the process uses now: the write-out
  // falls back to per_phase (phase= directories) and writes everything.
  rlimit saved {};
  REQUIRE(::getrlimit(RLIMIT_NOFILE, &saved) == 0);
  std::size_t open_now = 0;
  for ([[maybe_unused]] const auto& e : fs::directory_iterator("/proc/self/fd"))
  {
    ++open_now;
  }
  rlimit low = saved;
  low.rlim_cur = static_cast<rlim_t>(open_now + 64);
  REQUIRE(low.rlim_cur < saved.rlim_cur);
  // Both probe modes: with output_probe_overlap (default) the cells
  // dispatched together with the probes are written again as per_phase,
  // without it only the probes are.
  for (const bool overlap : {true, false}) {
    CAPTURE(overlap);
    fs::path dir;
    {
      REQUIRE(::setrlimit(RLIMIT_NOFILE, &low) == 0);
      const ScopeExit restore {[&saved] noexcept
                               { (void)::setrlimit(RLIMIT_NOFILE, &saved); }};
      auto planning = make_2scene_3phase_hydro_planning();
      planning.options.output_probe_overlap = overlap;
      dir = solve_and_write(std::move(planning),
                            OutputPartition::per_scene,
                            DataFormat::parquet,
                            "layout_fallback");
    }
    std::size_t phase_dirs = 0;
    std::size_t scene_parts = 0;
    for (const auto& e : fs::recursive_directory_iterator(dir)) {
      if (e.is_directory()
          && e.path().filename().string().starts_with("phase="))
      {
        ++phase_dirs;
      }
      if (e.is_regular_file() && e.path().filename() == "part.parquet"
          && e.path().parent_path().filename().string().starts_with("scene="))
      {
        ++scene_parts;
      }
    }
    CHECK(phase_dirs > 0);
    CHECK(scene_parts == 0);
    // Every cell written once, the probe cell included: same leaves as a
    // plain per_phase run.
    const auto ref = solve_and_write(make_2scene_3phase_hydro_planning(),
                                     OutputPartition::per_phase,
                                     DataFormat::parquet,
                                     "layout_fallback_ref");
    CHECK(per_phase_leaves(dir).size() == per_phase_leaves(ref).size());
    for (const auto& [key, file] : per_phase_leaves(ref)) {
      const auto& [stream, scene, phase] = key;
      CAPTURE(stream);
      const auto other = dir / stream / scene / phase / "part.parquet";
      REQUIRE(fs::exists(other));
      CHECK(read_parquet(other)->Equals(*read_parquet(file)));
    }
    fs::remove_all(dir);
    fs::remove_all(ref);
  }
}

TEST_CASE(
    "output_partition per_scene: output_probe_overlap and "
    "output_flush_parallel write the same files")  // NOLINT
{
  // The probe mode changes when cells are dispatched, never what is
  // written: every per_scene file holds the same rows in the same row
  // groups with the overlap on (any cap, 1 included) and off.
  const auto run =
      [](bool overlap, int cap, std::string_view tag, bool parallel = true)
  {
    auto planning = make_2scene_3phase_hydro_planning();
    planning.options.output_probe_overlap = overlap;
    planning.options.output_flush_parallel = parallel;
    planning.options.output_buffer_cells = cap;
    return solve_and_write(std::move(planning),
                           OutputPartition::per_scene,
                           DataFormat::parquet,
                           tag);
  };
  // The reference: the former behaviour (serial probe, serial drain).
  const auto ref =
      run(/*overlap=*/false, /*cap=*/0, "probe_serial", /*parallel=*/false);
  for (const int cap : {0, 1, 2, -1}) {
    CAPTURE(cap);
    // cap -1: auto cap, overlap on, output_flush_parallel off.
    const auto dir = cap >= 0
        ? run(/*overlap=*/true, cap, "probe_overlap")
        : run(/*overlap=*/true, 0, "probe_overlap", /*parallel=*/false);
    std::size_t files = 0;
    for (const auto& e : fs::recursive_directory_iterator(ref)) {
      if (!e.is_regular_file() || e.path().extension() != ".parquet") {
        continue;
      }
      const auto rel = fs::relative(e.path(), ref);
      CAPTURE(rel.string());
      CHECK_FALSE(e.path().filename().string().ends_with(".tmp"));
      REQUIRE(fs::exists(dir / rel));
      const auto a = open_parquet(dir / rel);
      const auto b = open_parquet(e.path());
      CHECK(a->num_row_groups() == b->num_row_groups());
      CHECK(read_parquet(dir / rel)->Equals(*read_parquet(e.path())));
      ++files;
    }
    CHECK(files > 0);
    std::size_t dir_files = 0;
    for (const auto& e : fs::recursive_directory_iterator(dir)) {
      if (e.is_regular_file() && e.path().extension() == ".parquet") {
        ++dir_files;
      }
    }
    CHECK(dir_files == files);
    fs::remove_all(dir);
  }
  fs::remove_all(ref);
}

TEST_CASE(
    "output_partition per_scene: CSV+zstd falls back to per_phase "
    "too")  // NOLINT
{
  // As above with CSV + zstd (each open file also holds a zstd context):
  // the fallback writes `_s<S>_p<P>.csv.zst` shards and no `_s<S>.csv.zst`.
  rlimit saved {};
  REQUIRE(::getrlimit(RLIMIT_NOFILE, &saved) == 0);
  std::size_t open_now = 0;
  for ([[maybe_unused]] const auto& e : fs::directory_iterator("/proc/self/fd"))
  {
    ++open_now;
  }
  rlimit low = saved;
  low.rlim_cur = static_cast<rlim_t>(open_now + 64);
  REQUIRE(low.rlim_cur < saved.rlim_cur);
  REQUIRE(::setrlimit(RLIMIT_NOFILE, &low) == 0);
  const auto dir = gtopt::test::unique_test_dir("layout_fallback_csv");
  {
    const ScopeExit restore {[&saved] noexcept
                             { (void)::setrlimit(RLIMIT_NOFILE, &saved); }};
    auto planning = make_2scene_3phase_hydro_planning();
    planning.options.output_directory = dir.string();
    planning.options.output_format = DataFormat::csv;
    planning.options.output_compression = CompressionCodec::zstd;
    planning.options.output_partition = OutputPartition::per_scene;
    PlanningLP planning_lp(std::move(planning));
    REQUIRE(planning_lp.resolve().has_value());
    planning_lp.write_out();
    CHECK(planning_lp.output_partition_effective()
          == OutputPartition::per_phase);
  }
  std::size_t shards = 0;
  for (const auto& e : fs::recursive_directory_iterator(dir)) {
    const auto name = e.path().filename().string();
    if (!name.ends_with(".csv.zst")) {
      continue;
    }
    const auto stem = name.substr(0, name.size() - 8);
    CHECK(per_phase_csv_suffix(stem));
    ++shards;
  }
  CHECK(shards > 0);
  fs::remove_all(dir);
}
#endif

TEST_CASE("output_partition per_scene: skipped probe cell, cap 1")  // NOLINT
{
  //: the first cell has no output (an infeasible scene of
  // the simulation), so the probes are phases 2 and 3 of scene 1; with
  // output_buffer_cells = 1 the dispatcher must still make progress (the
  // last-phase probe stays pending until phase 2 is written).  The rows
  // equal a per_phase run with the same skipped cell.
  const auto run = [](OutputPartition layout, std::string_view tag)
  {
    auto planning = make_2scene_3phase_hydro_planning();
    const auto dir = gtopt::test::unique_test_dir(tag);
    planning.options.output_directory = dir.string();
    planning.options.output_format = DataFormat::parquet;
    planning.options.output_partition = layout;
    planning.options.output_buffer_cells = 1;
    PlanningLP planning_lp(std::move(planning));
    REQUIRE(planning_lp.resolve().has_value());
    planning_lp.systems().front().front().set_output_skipped(/*v=*/true);
    planning_lp.write_out();
    CHECK(planning_lp.output_partition_effective() == layout);
    return dir;
  };
  const auto a = run(OutputPartition::per_scene, "probe_skip_scene");
  const auto b = run(OutputPartition::per_phase, "probe_skip_phase");
  const auto leaves = per_phase_leaves(b);
  REQUIRE_FALSE(leaves.empty());
  std::size_t compared = 0;
  for (const auto& [key, file] : leaves) {
    const auto& [stream, scene, phase] = key;
    CAPTURE(stream);
    CAPTURE(scene);
    CAPTURE(phase);
    const auto merged = a / stream / scene / "part.parquet";
    REQUIRE(fs::exists(merged));
    const auto phase_uid = std::stoi(phase.substr(6));  // "phase=<P>"
    const auto all = read_parquet(merged);
    const auto ph = int_column(*all, "phase");
    const auto want = read_parquet(file);
    CHECK(std::ranges::count(ph, phase_uid) == want->num_rows());
    ++compared;
  }
  CHECK(compared > 0);
  fs::remove_all(a);
  fs::remove_all(b);
}

TEST_CASE(
    "output_partition: JSON keeps per_phase one option away and "
    "output_buffer_cells round-trips")  // NOLINT
{
  const auto old_layout = daw::json::from_json<PlanningOptions>(
      std::string_view {R"({"output_partition": "per_phase"})"});
  CHECK(PlanningOptionsLP {old_layout}.output_partition()
        == OutputPartition::per_phase);
  const auto unset =
      daw::json::from_json<PlanningOptions>(std::string_view {"{}"});
  CHECK_FALSE(unset.output_partition.has_value());
  CHECK(PlanningOptionsLP {unset}.output_partition()
        == OutputPartition::per_scene);
  CHECK(PlanningOptionsLP {unset}.output_buffer_cells() == 0);  // auto
  CHECK(PlanningOptionsLP::default_output_buffer_cells == 512);

  const auto capped = daw::json::from_json<PlanningOptions>(
      std::string_view {R"({"output_buffer_cells": 12})"});
  CHECK(PlanningOptionsLP {capped}.output_buffer_cells() == 12);
  const std::string round = daw::json::to_json(capped);
  CHECK(round.contains(R"("output_buffer_cells":12)"));
  const auto negative = daw::json::from_json<PlanningOptions>(
      std::string_view {R"({"output_buffer_cells": -3})"});
  CHECK(PlanningOptionsLP {negative}.output_buffer_cells() == 0);

  // output_probe_overlap: default on, `false` round-trips.
  CHECK(PlanningOptionsLP {unset}.output_probe_overlap());
  const auto serial = daw::json::from_json<PlanningOptions>(
      std::string_view {R"({"output_probe_overlap": false})"});
  CHECK_FALSE(PlanningOptionsLP {serial}.output_probe_overlap());
  CHECK(daw::json::to_json(serial).contains(R"("output_probe_overlap":false)"));
  PlanningOptions merged = unset;
  merged.merge(PlanningOptions {serial});
  CHECK_FALSE(PlanningOptionsLP {merged}.output_probe_overlap());

  // output_flush_parallel: default off, `true` round-trips.
  CHECK_FALSE(PlanningOptionsLP {unset}.output_flush_parallel());
  const auto parallel = daw::json::from_json<PlanningOptions>(
      std::string_view {R"({"output_flush_parallel": true})"});
  CHECK(PlanningOptionsLP {parallel}.output_flush_parallel());
  CHECK(
      daw::json::to_json(parallel).contains(R"("output_flush_parallel":true)"));
}

TEST_CASE("output_partition: an unset option writes per_scene")  // NOLINT
{
  // The behaviour change of 2026-12: no `output_partition` in the case
  // = one file per (stream, scene), no `phase=` directories.
  auto planning = make_2scene_3phase_hydro_planning();
  const auto dir = gtopt::test::unique_test_dir("layout_default");
  planning.options.output_directory = dir.string();
  planning.options.output_format = DataFormat::parquet;
  REQUIRE_FALSE(planning.options.output_partition.has_value());
  {
    PlanningLP planning_lp(std::move(planning));
    REQUIRE(planning_lp.resolve().has_value());
    planning_lp.write_out();
    CHECK_FALSE(planning_lp.output_interrupted());
  }
  std::size_t scene_parts = 0;
  for (const auto& e : fs::recursive_directory_iterator(dir)) {
    if (e.is_directory()) {
      CHECK_FALSE(e.path().filename().string().starts_with("phase="));
    }
    if (e.is_regular_file() && e.path().filename() == "part.parquet") {
      CHECK(e.path().parent_path().filename().string().starts_with("scene="));
      ++scene_parts;
    }
  }
  CHECK(scene_parts > 0);
  fs::remove_all(dir);
}

TEST_CASE(
    "output_partition per_scene: a fast stop during the write-out keeps "
    "cut files hidden")  // NOLINT
{
  //: a second SIGTERM before the cells are dispatched. The
  // probes (phases 1 and 3 of scene 1) are already queued; phase 2 is
  // never written, so scene 1's files are closed (readable) but keep
  // their hidden staging names, and scene 2 writes nothing.  The runner
  // turns `output_interrupted()` into exit 5.
  const SinkKeepPartialGuard keep_partial;
  auto& control = ProcessControl::instance();
  const ScopeExit reset {[&control] noexcept { control.reset_for_testing(); }};
  auto planning = make_2scene_3phase_hydro_planning();
  const auto dir = gtopt::test::unique_test_dir("layout_fast_stop");
  planning.options.output_directory = dir.string();
  planning.options.output_format = DataFormat::parquet;
  planning.options.output_partition = OutputPartition::per_scene;
  planning.options.output_buffer_cells = 1;
  PlanningLP planning_lp(std::move(planning));
  REQUIRE(planning_lp.resolve().has_value());
  std::ignore = control.request_stop(StopLevel::fast, "test");
  planning_lp.write_out();
  CHECK(planning_lp.output_interrupted());
  std::size_t finals = 0;
  std::size_t kept = 0;
  for (const auto& e : fs::recursive_directory_iterator(dir)) {
    const auto name = e.path().filename().string();
    if (name == "part.parquet") {
      ++finals;
    }
    if (name == ".part.parquet.tmp") {
      ++kept;
      CHECK(e.path().parent_path().filename() == "scene=1");
      const auto table = read_parquet(e.path());
      for (const auto p : int_column(*table, "phase")) {
        CHECK(p != 2);
      }
      CHECK(std::ranges::contains(partial_outputs(), e.path().string()));
    }
  }
  CHECK(finals == 0);
  CHECK(kept > 0);
  fs::remove_all(dir);
}

TEST_CASE("output_partition per_scene: option parses and defaults")  // NOLINT
{
  // per_scene is the default since 2026-12; per_phase stays one option
  // away (JSON `output_partition`, CLI `--set output_partition=per_phase`).
  CHECK(PlanningOptionsLP {}.output_partition() == OutputPartition::per_scene);
  CHECK(PlanningOptionsLP::default_output_partition
        == OutputPartition::per_scene);
  CHECK(require_enum<OutputPartition>("output_partition", "per_phase")
        == OutputPartition::per_phase);
  {
    PlanningOptions keep_old;
    keep_old.output_partition = OutputPartition::per_phase;
    CHECK(PlanningOptionsLP {keep_old}.output_partition()
          == OutputPartition::per_phase);
  }
  CHECK(enum_name(OutputPartition::per_scene) == "per_scene");
  CHECK(require_enum<OutputPartition>("output_partition", "per_scene")
        == OutputPartition::per_scene);
  PlanningOptions a;
  PlanningOptions b;
  b.output_partition = OutputPartition::per_scene;
  a.merge(std::move(b));
  CHECK(PlanningOptionsLP {a}.output_partition() == OutputPartition::per_scene);
}

TEST_CASE(
    "clear_other_layout_leaves: only the other layout's leaves")  // NOLINT
{
  //.
  const auto root = gtopt::test::unique_test_dir("clear_other_layout");
  const auto touch = [](const fs::path& f)
  {
    fs::create_directories(f.parent_path());
    std::ofstream {f} << "x";
  };
  const std::vector<Uid> phases {1, 2};
  SUBCASE("per_scene parquet removes scene=S/phase=*/part.parquet")
  {
    const auto ds = root / "Generator" / "generation_sol.parquet";
    touch(ds / "scene=1" / "phase=1" / "part.parquet");
    touch(ds / "scene=1" / "phase=2" / "part.parquet.gtseal");
    touch(ds / "scene=1" / "phase=3" / "notes.txt");  // not a leaf: kept
    touch(ds / "scene=2" / "phase=1" / "part.parquet");  // other scene
    clear_other_layout_leaves(
        "parquet", ds / "scene=1" / "part", /*per_scene=*/true, phases);
    CHECK_FALSE(fs::exists(ds / "scene=1" / "phase=1"));
    CHECK_FALSE(fs::exists(ds / "scene=1" / "phase=2"));
    CHECK(fs::exists(ds / "scene=1" / "phase=3" / "notes.txt"));
    CHECK(fs::exists(ds / "scene=2" / "phase=1" / "part.parquet"));
  }
  SUBCASE("per_phase parquet removes scene=S/part.parquet")
  {
    const auto ds = root / "Generator" / "generation_sol.parquet";
    touch(ds / "scene=1" / "part.parquet");
    touch(ds / "scene=2" / "part.parquet");
    clear_other_layout_leaves("parquet",
                              ds / "scene=1" / "phase=1" / "part",
                              /*per_scene=*/false);
    CHECK_FALSE(fs::exists(ds / "scene=1" / "part.parquet"));
    CHECK(fs::exists(ds / "scene=2" / "part.parquet"));
  }
  SUBCASE("per_scene CSV removes _s<S>_p<P> of every phase and codec")
  {
    const auto dir = root / "Generator";
    touch(dir / "generation_sol_s1_p1.csv");
    touch(dir / "generation_sol_s1_p2.csv.zst");
    touch(dir / "generation_sol_s1_p2.csv.gz.gtseal");
    touch(dir / "generation_sol_s2_p1.csv");  // other scene
    touch(dir / "generation_cost_s1_p1.csv");  // other stream
    clear_other_layout_leaves(
        "csv", dir / "generation_sol_s1", /*per_scene=*/true, phases);
    CHECK_FALSE(fs::exists(dir / "generation_sol_s1_p1.csv"));
    CHECK_FALSE(fs::exists(dir / "generation_sol_s1_p2.csv.zst"));
    CHECK_FALSE(fs::exists(dir / "generation_sol_s1_p2.csv.gz.gtseal"));
    CHECK(fs::exists(dir / "generation_sol_s2_p1.csv"));
    CHECK(fs::exists(dir / "generation_cost_s1_p1.csv"));
  }
  SUBCASE("per_phase CSV removes _s<S>.csv of every codec")
  {
    const auto dir = root / "Generator";
    touch(dir / "generation_sol_s1.csv");
    touch(dir / "generation_sol_s1.csv.zst");
    touch(dir / "generation_sol_s12.csv");  // another scene
    clear_other_layout_leaves(
        "csv", dir / "generation_sol_s1_p3", /*per_scene=*/false);
    CHECK_FALSE(fs::exists(dir / "generation_sol_s1.csv"));
    CHECK_FALSE(fs::exists(dir / "generation_sol_s1.csv.zst"));
    CHECK(fs::exists(dir / "generation_sol_s12.csv"));
  }
  fs::remove_all(root);
}

TEST_CASE(
    "output_partition: a rerun in the other layout leaves one layout "
    "per stream")  // NOLINT
{
  //: per_phase, then per_scene, then per_phase again into
  // ONE output directory, Parquet and CSV.  After each run every stream
  // holds only the leaves of the layout just written.
  for (const auto format : {DataFormat::parquet, DataFormat::csv}) {
    CAPTURE(static_cast<int>(format));
    const auto dir = gtopt::test::unique_test_dir("layout_rerun");
    const auto run = [&](OutputPartition layout)
    {
      auto planning = make_2scene_3phase_hydro_planning();
      planning.options.output_directory = dir.string();
      planning.options.output_format = format;
      planning.options.output_partition = layout;
      PlanningLP planning_lp(std::move(planning));
      REQUIRE(planning_lp.resolve().has_value());
      planning_lp.write_out();
    };
    const auto count = [&]
    {
      std::size_t per_phase = 0;
      std::size_t per_scene = 0;
      for (const auto& e : fs::recursive_directory_iterator(dir)) {
        if (!e.is_regular_file()) {
          continue;
        }
        const auto name = e.path().filename().string();
        const auto parent = e.path().parent_path().filename().string();
        if (name == "part.parquet") {
          (parent.starts_with("phase=") ? per_phase : per_scene) += 1;
        } else if (e.path().parent_path() != dir
                   && (name.ends_with(".csv.zst") || name.ends_with(".csv")))
        {
          const auto stem = name.substr(0, name.find(".csv"));
          if (per_phase_csv_suffix(stem)) {
            ++per_phase;
          } else if (per_scene_csv_suffix(stem)) {
            ++per_scene;
          }
        }
      }
      return std::pair {per_phase, per_scene};
    };
    run(OutputPartition::per_phase);
    const auto [p1, s1] = count();
    CHECK(p1 > 0);
    CHECK(s1 == 0);
    run(OutputPartition::per_scene);
    const auto [p2, s2] = count();
    CHECK(p2 == 0);
    CHECK(s2 > 0);
    run(OutputPartition::per_phase);
    const auto [p3, s3] = count();
    CHECK(p3 == p1);
    CHECK(s3 == 0);
    fs::remove_all(dir);
  }
}
