// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      spill_store.hpp
 * @brief     Shared run-scoped spill-file manager: one temp directory, one
 *            async writer thread, checksummed compressed blobs
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every spill of gtopt (LP label metadata, `output_plan_storage = disk`
 * output plans) goes through one `SpillStore`:
 *
 *  - **Directory lifecycle.**  The store creates its directory, registers
 *    it with `temp_registry` (removed on a forced exit / terminate / signal
 *    re-raise) and removes it recursively on destruction, so the files go
 *    away on success, on an exception unwinding the run and on an abort.
 *    `unique_dir(parent, prefix)` gives a per-process, per-store name, so
 *    two runs (or two stores) under one parent never share files.
 *  - **Async writes.**  `submit(key, writer)` queues a write job and returns
 *    at once: the caller frees its copy while one background thread
 *    writes.  `wait(key)` blocks until that key is on disk; `drain()` until
 *    everything is.
 *  - **Blobs.**  `put_blob` / `get_blob` store a `CompressedBuffer`
 *    (the low_memory snapshot codec + XXH3-64 checksum of
 *    `memory_compress.hpp`) as one file with a versioned header.  A
 *    truncated or foreign file is an error naming it; the checksum is
 *    verified by `CompressedBuffer::decompress_data()` after the read
 *    (`MemoryChecksumError`), exactly as for an in-memory snapshot.
 *    `get_blob` always reads the file (no cache): a blob can be read
 *    again after the caller evicted its in-memory copy.
 *
 * File writes go through `fio::write_atomic` (no truncated file under a
 * final name).  Thread-safe.
 */

#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <set>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>

#include <gtopt/memory_compress.hpp>
#include <gtopt/std_compat.hpp>

namespace gtopt
{

class SpillStore
{
public:
  /// A write job: writes the file(s) of one key; @p stem = `dir() / key`
  /// (the job picks the extension).  Runs on the store's worker thread; an
  /// exception is logged with the key and the store goes on.
  using Writer =
      gtopt::compat::move_only_function<void(const std::filesystem::path&)>;

  /// Blob file header magic and version (`put_blob` / `get_blob`).
  static constexpr std::uint64_t kBlobMagic = 0x314C4C4950535447ULL;
  static constexpr std::uint32_t kBlobVersion = 1;
  static constexpr std::string_view kBlobExtension = ".gtspill";

  /// Use exactly @p dir (created if missing, removed on destruction).
  explicit SpillStore(std::filesystem::path dir);
  ~SpillStore();

  SpillStore(const SpillStore&) = delete;
  SpillStore& operator=(const SpillStore&) = delete;
  SpillStore(SpillStore&&) = delete;
  SpillStore& operator=(SpillStore&&) = delete;

  /// `<parent>/<prefix>-<pid>-<n>`: unique per process and per call.
  [[nodiscard]] static std::filesystem::path unique_dir(
      const std::filesystem::path& parent, std::string_view prefix);

  [[nodiscard]] const std::filesystem::path& dir() const noexcept
  {
    return m_dir_;
  }

  /// Queue @p writer for @p key (re-submitting a key overwrites it).
  void submit(std::string key, Writer writer);

  /// Block until @p key is on disk.  False when @p key was never
  /// submitted (or was erased).
  [[nodiscard]] bool wait(const std::string& key);

  /// Block until every queued write is done.
  void drain();

  /// Whether @p key was submitted and not erased.
  [[nodiscard]] bool known(const std::string& key) const;

  /// Queue the write of @p buf as the blob of @p key.  @p buf must not be
  /// an XOR delta (`xor_base`): a blob file is self-contained.
  /// @throws std::invalid_argument on an XOR-delta buffer.
  void put_blob(std::string key, CompressedBuffer buf);

  /// Read the blob of @p key back (waits for its write).  The checksum is
  /// verified by the caller's `decompress_data()`.
  /// @throws std::runtime_error when @p key is unknown, the file is
  ///         missing, truncated, has a foreign header or the write failed.
  [[nodiscard]] CompressedBuffer get_blob(const std::string& key);

  /// Remove the file(s) of @p key (after its pending write).
  void erase(const std::string& key);

  /// Path of the blob file of @p key.
  [[nodiscard]] std::filesystem::path blob_path(const std::string& key) const;

  /// Bytes written by `put_blob` so far (stats / tests).
  [[nodiscard]] std::size_t blob_bytes_written() const noexcept;

private:
  void worker_loop(const std::stop_token& stop);

  std::filesystem::path m_dir_;

  mutable std::mutex m_mtx_;
  std::condition_variable m_cv_;
  std::deque<std::pair<std::string, Writer>> m_queue_;
  std::multiset<std::string> m_pending_;  ///< queued / in flight
  std::set<std::string> m_known_;
  std::set<std::string> m_failed_;  ///< last write of the key threw
  std::size_t m_blob_bytes_ {0};
  std::jthread m_worker_;
};

}  // namespace gtopt
