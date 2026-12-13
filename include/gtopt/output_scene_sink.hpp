/**
 * @file      output_scene_sink.hpp
 * @brief     Ordered per-scene writer of the `per_scene` result layout
 * @date      2026-12-04
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Under `output_partition = per_scene` every result stream of a scene is ONE
 * file, `<Class>/<field>_<kind>.parquet/scene=<S>/part.parquet` (CSV
 * `<Class>/<field>_<kind>_s<S>.csv[.zst|.gz]`), with one row group per
 * phase written in phase order.  Cells are written by concurrent pool
 * tasks in any order, so `OutputSceneSink` queues each cell's tables per
 * FILE and writes a file's phase only when every earlier phase of that
 * file is written:
 *
 *  - `begin_cell()` (optional) counts a dispatched cell as pending, so a
 *    dispatcher can bound the cells in flight + queued (`wait_for_room`);
 *  - `add()` queues the tables of one (scene, phase) cell, one queue per
 *    (scene, stream) file;
 *  - `cell_done()` marks the cell finished (written or skipped) and drains
 *    every file of the scene that can advance.  Ordering is per FILE: two
 *    streams of one scene are written by different threads at the same
 *    time, and a file that another thread is writing is skipped (that
 *    thread picks the new phase up), so no thread ever waits for another;
 *  - `drain()` writes whatever any scene can write (a producing task at
 *    the cap helps instead of producing more);
 *  - `finish()` writes what is left (phases never marked done are written
 *    in order too) and closes every file.
 *
 * Failures: a stream whose open or write fails is marked failed for the
 * run and never reopened (a reopen would truncate the phases already
 * written); every failure is recorded (`output_write_status.hpp`), which
 * turns the exit code into 7.
 *
 * Staging: every file is written under a hidden sibling
 * `.<name>.tmp` and renamed to its final name only after it closed with
 * every phase.  A failed stream's staging file is deleted; a scene that
 * `finish` had to cut short (fast stop) keeps its closed files under the
 * staging name (`record_partial_output`).  A reader never sees a partial
 * file under a final name.
 *
 * The bytes are deterministic: each file's row groups always follow phase
 * order, no matter which task finished first.
 */

#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <gtopt/arrow_types.hpp>
#include <gtopt/basic_types.hpp>
#include <gtopt/output_encoding.hpp>

namespace gtopt
{

/// One result-stream table of a cell, ready to be written.
struct OutputShard
{
  /// Destination without extension (`.../scene=<S>/part`, `..._s<S>`).
  std::filesystem::path stem;
  ArrowTable table;
};

/// Counters of one `OutputSceneSink` (for logs and tests).
struct OutputSceneSinkStats
{
  std::size_t files {0};  ///< files opened (one per stream x scene)
  std::size_t row_groups {0};  ///< non-empty phase tables written
  /// Parquet row groups started in the files.  Equal to `row_groups`
  /// with one row group per phase (`OutputEncoding::row_group_rows`
  /// <= 0); fewer when a row group holds several phases.
  std::size_t file_row_groups {0};
  /// Peak rows / bytes held in open (not yet closed) row groups, summed
  /// over every open file (`OutputEncoding::row_group_rows` > 0).  The
  /// bytes are the in-memory Arrow size of those rows: an upper bound of
  /// the encoded pages the Parquet writer keeps until the row group is
  /// closed.
  std::int64_t max_row_group_buffer_rows {0};
  std::int64_t max_row_group_buffer_bytes {0};
  /// Peak (scene, phase) cells finished but not yet fully written (their
  /// tables wait for an earlier phase of the same file).
  std::size_t max_buffered_cells {0};
  /// Peak (scene, phase) cells pending: begun (or touched) and not yet
  /// fully written.  `wait_for_room(cap)` keeps it at most `cap` (plus
  /// the expansion of one merged cell).
  std::size_t max_pending_cells {0};
  std::size_t max_open_files {0};  ///< peak files open at once
  std::size_t max_parallel_writes {0};  ///< peak files written at once
  std::size_t errors {0};  ///< failed opens / writes / closes
  /// Streams whose open or write failed: marked failed for the run, never
  /// reopened (a reopen would truncate the phases already written).
  std::size_t failed_streams {0};
  /// Tables not written: the failing one, every later table of a failed
  /// stream, tables of an unknown phase or arriving after their cell was
  /// done, and everything `discard()` dropped.
  std::size_t dropped_tables {0};
  /// Files closed with only part of their phases (a scene cut short by a
  /// fast stop): kept under their hidden staging name `.<name>.tmp`,
  /// never renamed to the final one.
  std::size_t partial_files {0};
  /// `wait_for_room` calls that had to wait, and their total wait time.
  std::size_t wait_blocks {0};
  double wait_seconds {0.0};
  /// Where the write-out time goes, summed over every writing thread
  /// (seconds): opening files (incl. the other-layout cleanup), encoding
  /// and writing row groups, and closing (footer + rename).
  double open_seconds {0.0};
  double encode_seconds {0.0};
  double close_seconds {0.0};
  /// Time a (file, phase) table waited between its cell being done and
  /// its write starting: total over all of them and the largest.
  double queue_seconds {0.0};
  double max_queue_seconds {0.0};
  /// Wall time of `finish()` (the tail flushed after the last cell).
  double finish_seconds {0.0};
  /// File flushes handed to the flush executor (`set_flush_executor`).
  std::size_t flush_tasks {0};
};

/// Remove the leaves the OTHER layout wrote for one (stream, scene)
///, so a rerun into the same output directory never leaves
/// both layouts of a stream for a reader to mix.  @p stem: the file being
/// written, without extension — `per_scene` (@p per_scene true):
/// `<field>.parquet/scene=<S>/part` / `<field>_s<S>`, whose per_phase
/// leaves `scene=<S>/phase=*/part.parquet` (every `phase=` directory) /
/// `<field>_s<S>_p<P>.csv[.zst|.gz]` (each of @p phase_uids) go;
/// `per_phase`: `.../scene=<S>/phase=<P>/part` / `<field>_s<S>_p<P>`,
/// whose per_scene leaf `scene=<S>/part.parquet` / `<field>_s<S>.csv...`
/// goes.  Sealed twins (`.gtseal`) too; nothing else (no recursive
/// removal).  Never throws.
void clear_other_layout_leaves(std::string_view format,
                               const std::filesystem::path& stem,
                               bool per_scene,
                               std::span<const Uid> phase_uids = {}) noexcept;

/// Open-file budget of a `per_scene` write-out.
struct PerSceneFdBudget
{
  std::size_t streams_budget {0};  ///< streams per scene + margin
  std::size_t open_scenes {0};  ///< scenes whose files may be open at once
  std::uint64_t needed {0};  ///< streams_budget x open_scenes + reserved
};

/// Descriptors kept free for the rest of the process (solver plugins,
/// logs, sockets, Arrow / jemalloc internals, the per_phase writers).
inline constexpr std::uint64_t per_scene_reserved_fds = 256;

/// The budget for @p streams streams per scene (the probe's count),
/// @p scene_slots scenes of output (original scenes under a merge),
/// at most @p cap pending cells and LP scenes expanding to at most
/// @p max_expansion original scenes: margin +25 % + 8 streams (fields
/// only middle phases write), (cap + 1) x max_expansion open scenes at
/// most, plus `per_scene_reserved_fds`.
[[nodiscard]] PerSceneFdBudget per_scene_fd_budget(
    std::size_t streams,
    std::size_t scene_slots,
    std::size_t cap,
    std::size_t max_expansion) noexcept;

/// The probe cells of a `per_scene` write-out, as indexes
/// into the scene-major cell list (@p skipped: one flag per cell, true =
/// no output): the first cell with output, and the last cell with output
/// of the same scene when it is another one.  Empty when no cell has
/// output.
[[nodiscard]] std::vector<std::size_t> per_scene_probe_cells(
    std::span<const std::uint8_t> skipped, std::size_t num_phases);

/// Files removed by `clear_other_layout_leaves` since start (for logs).
[[nodiscard]] std::size_t other_layout_leaves_removed() noexcept;

class OutputSceneSink
{
public:
  /// @p format / @p compression: `options.output_format()` /
  /// `options.output_compression()`.  @p phase_uids: every phase of the
  /// planning, in order.  @p scene_expansion: LP scene uid -> original
  /// scene uids for a nonanticipative scene merge (a merged cell finishes
  /// every original scene's slot); empty for plain runs.  @p hold: queue
  /// only, write nothing until `release()` (the probe of `write_out`).
  /// @p encoding: row-group size and column encodings of the Parquet
  /// files (`options.output_encoding()`); the default is the former
  /// writer (one row group per phase).
  OutputSceneSink(
      std::string format,
      std::string compression,
      std::vector<Uid> phase_uids,
      std::unordered_map<Uid, std::vector<Uid>> scene_expansion = {},
      bool hold = false,
      OutputEncoding encoding = {});
  OutputSceneSink(const OutputSceneSink&) = delete;
  OutputSceneSink& operator=(const OutputSceneSink&) = delete;
  OutputSceneSink(OutputSceneSink&&) = delete;
  OutputSceneSink& operator=(OutputSceneSink&&) = delete;
  /// Calls `finish()`.
  ~OutputSceneSink();

  /// Count cell (@p scene_uid = LP scene, @p phase_uid) as pending from
  /// now on (its dispatch).  Optional: `add` / `cell_done` count a cell
  /// that was not begun.  Thread-safe, idempotent.
  void begin_cell(Uid scene_uid, Uid phase_uid);

  /// Queue the tables of cell (@p scene_uid, @p phase_uid).  @p scene_uid
  /// is the scene the tables belong to (an ORIGINAL scene under a merge).
  /// Thread-safe; may be called several times for one cell, never after
  /// the cell is done (late tables are dropped and recorded as failures).
  void add(Uid scene_uid, Uid phase_uid, std::vector<OutputShard> shards);

  /// Mark cell (@p scene_uid, @p phase_uid) done; @p scene_uid is the LP
  /// scene (expanded through `scene_expansion`).  Then writes, on the
  /// calling thread, every file of the scene that can advance and that no
  /// other thread is writing (unless held).  Thread-safe, idempotent.
  void cell_done(Uid scene_uid, Uid phase_uid);

  /// Write every file of any scene that can advance and that no other
  /// thread is writing.  Never waits.  No-op while held.  Thread-safe.
  void drain();

  /// Block the calling thread until fewer than @p cap cells are pending.
  /// For a DISPATCHER thread only (never a pool worker): the pending
  /// cells are finished and written by other threads.  @p cap 0 = 1.
  void wait_for_room(std::size_t cap);

  /// Cells pending now (see `OutputSceneSinkStats::max_pending_cells`).
  [[nodiscard]] std::size_t pending_cells() const;

  /// Most distinct streams (files) queued or written for one scene.
  [[nodiscard]] std::size_t max_streams_per_scene() const;

  /// End the hold of the constructor and write what can be written
  /// (@p drain false: write nothing now -- the caller has a pool task call
  /// `drain()` instead of writing the queued backlog on its own thread).
  void release(bool drain = true);

  /// Drop every queued table and write nothing more (the `per_phase`
  /// fallback of `write_out`, before any file was opened).  Files already
  /// open are closed.  Implies `finish()`.
  void discard() noexcept;

  /// Write every queued table in phase order and close all files.
  /// Idempotent; call once every task that may `add` has finished.
  void finish() noexcept;

  [[nodiscard]] OutputSceneSinkStats stats() const;

  /// Test / diagnostics hook: called (no lock held) right before each
  /// phase table is written to file @p filename.  Set before use.
  void set_write_observer(std::function<void(std::string_view)> observer);

  /// Runs a flush job elsewhere (a pool task); false = not accepted, the
  /// caller runs it.  Never runs the job inline itself.
  using FlushExecutor = std::function<bool(std::function<void()>)>;

  /// Hand file flushes to @p executor (`output_flush_parallel`): a
  /// thread that finds several files ready writes ONE of them and hands
  /// each other file to the executor, so the files of a scene are
  /// written in parallel instead of one after the other by the thread
  /// that finished the cell (and by `finish` at the end).  Empty =
  /// every flush on the calling thread.  Set before the first
  /// `cell_done` / `release`; every job has run when `finish` or
  /// `discard` returns, so the executor may die after either.
  void set_flush_executor(FlushExecutor executor);

private:
  struct StreamWriter;
  struct FileQueue;
  struct Scene;

  [[nodiscard]] Scene& scene_locked(Uid scene_uid);
  [[nodiscard]] std::size_t phase_index(Uid phase_uid) const;
  [[nodiscard]] std::vector<Uid> targets(Uid lp_scene_uid) const;
  void count_pending_locked(Scene& sc, std::size_t idx);
  void retire_locked(Scene& sc, std::size_t idx);
  /// Drain the files of @p only (nullptr = every scene); lock held on
  /// entry and exit, released while encoding.  True when any file was
  /// written or handed to the flush executor.
  bool drain_locked(std::unique_lock<std::mutex>& lock, Scene* only);
  [[nodiscard]] bool can_advance_locked(const Scene& sc,
                                        const FileQueue& fq) const;
  /// The job of one handed-off file flush.
  void run_flush_job(Scene& sc, FileQueue& fq) noexcept;
  /// Write / drop one file's run of ready phases; lock held on entry and
  /// exit, released while encoding.
  void flush_file_locked(std::unique_lock<std::mutex>& lock,
                         Scene& sc,
                         FileQueue& fq);

  std::string m_format_;
  std::string m_compression_;
  OutputEncoding m_encoding_ {};
  std::vector<Uid> m_phase_uids_;
  std::unordered_map<Uid, std::size_t> m_phase_index_;
  std::unordered_map<Uid, std::vector<Uid>> m_scene_expansion_;
  std::function<void(std::string_view)> m_write_observer_ {};
  FlushExecutor m_flush_executor_ {};

  /// One lock for the bookkeeping (never held while encoding or doing
  /// file I/O): a few lock operations per (cell, stream).
  mutable std::mutex m_mutex_;
  std::condition_variable m_room_;  ///< pending cells dropped / flush end
  std::map<Uid, std::unique_ptr<Scene>> m_scenes_;
  OutputSceneSinkStats m_stats_ {};
  std::size_t m_pending_ {0};
  std::size_t m_buffered_ {0};
  std::size_t m_open_files_ {0};
  /// Rows / bytes in open row groups, over every open file.
  std::int64_t m_rg_buffer_rows_ {0};
  std::int64_t m_rg_buffer_bytes_ {0};
  std::size_t m_writing_ {0};
  std::size_t m_scheduled_ {0};  ///< flush jobs handed off, not yet run
  bool m_hold_ {false};
  bool m_finished_ {false};
};

}  // namespace gtopt
