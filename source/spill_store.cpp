// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      spill_store.cpp
 * @brief     Shared run-scoped spill-file manager (see header)
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <array>
#include <atomic>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <tuple>
#include <vector>

#include <gtopt/file_io.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/spill_store.hpp>
#include <gtopt/temp_registry.hpp>
#include <unistd.h>

namespace gtopt
{

namespace
{

/// Fixed-size header of a blob file, little-endian host layout (the file
/// is written and read by the same process).
struct SpillBlobHeader
{
  std::uint64_t magic {SpillStore::kBlobMagic};
  std::uint32_t version {SpillStore::kBlobVersion};
  std::uint8_t codec {0};
  std::uint8_t has_checksum {0};
  std::array<std::uint8_t, 2> pad {};
  std::uint64_t original_size {0};
  std::uint64_t checksum {0};
  std::uint64_t data_size {0};
};
static_assert(sizeof(SpillBlobHeader) == 40);

[[nodiscard]] std::string spill_blob_encode(const CompressedBuffer& buf)
{
  SpillBlobHeader h;
  h.codec = static_cast<std::uint8_t>(buf.codec);
  h.has_checksum = buf.checksum.has_value() ? 1 : 0;
  h.original_size = buf.original_size;
  h.checksum = buf.checksum.value_or(0);
  h.data_size = buf.data.size();
  std::string out(sizeof(h) + buf.data.size(), '\0');
  std::memcpy(out.data(), &h, sizeof(h));
  if (!buf.data.empty()) {
    std::memcpy(out.data() + sizeof(h), buf.data.data(), buf.data.size());
  }
  return out;
}

[[nodiscard]] CompressedBuffer spill_blob_decode(
    const std::filesystem::path& path)
{
  auto in = sandbox_ifstream(path, std::ios::in | std::ios::binary);
  if (!in) {
    throw std::runtime_error(
        std::format("spill: cannot read '{}'", path.string()));
  }
  const std::vector<char> raw((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
  SpillBlobHeader h;
  if (raw.size() < sizeof(h)) {
    throw std::runtime_error(std::format(
        "spill: '{}' is truncated ({} bytes)", path.string(), raw.size()));
  }
  std::memcpy(&h, raw.data(), sizeof(h));
  if (h.magic != SpillStore::kBlobMagic
      || h.version != SpillStore::kBlobVersion)
  {
    throw std::runtime_error(
        std::format("spill: '{}' is not a gtopt spill blob v{}",
                    path.string(),
                    SpillStore::kBlobVersion));
  }
  if (raw.size() - sizeof(h) != h.data_size) {
    throw std::runtime_error(
        std::format("spill: '{}' holds {} data bytes, header says {}",
                    path.string(),
                    raw.size() - sizeof(h),
                    h.data_size));
  }
  CompressedBuffer buf;
  buf.codec = static_cast<CompressionCodec>(h.codec);
  buf.original_size = h.original_size;
  if (h.has_checksum != 0) {
    buf.checksum = h.checksum;
  }
  buf.data.assign(raw.begin() + static_cast<std::ptrdiff_t>(sizeof(h)),
                  raw.end());
  return buf;
}

[[nodiscard]] std::atomic<std::uint64_t>& spill_dir_counter() noexcept
{
  static std::atomic<std::uint64_t> counter {0};
  return counter;
}

}  // namespace

SpillStore::SpillStore(std::filesystem::path dir)
    : m_dir_(std::move(dir))
{
  std::error_code ec;
  sandbox_create_directories(m_dir_, ec);
  // Forced exit / terminate / signal re-raise: removed with the other
  // tracked temporaries (the destructor does it otherwise).
  temp_registry::track(m_dir_, temp_registry::TempKind::directory);
  m_worker_ =
      std::jthread([this](const std::stop_token& stop) { worker_loop(stop); });
}

SpillStore::~SpillStore()
{
  {
    // Request the stop under the mutex the worker's predicate is evaluated
    // with: otherwise the worker can test the predicate (false), lose the
    // notify sent before it blocks, and sleep forever, deadlocking join().
    const std::scoped_lock lock(m_mtx_);
    m_worker_.request_stop();
  }
  m_cv_.notify_all();
  if (m_worker_.joinable()) {
    m_worker_.join();  // no in-flight write survives this point
  }
  std::error_code ec;
  std::filesystem::remove_all(m_dir_, ec);
  temp_registry::untrack(m_dir_);
}

std::filesystem::path SpillStore::unique_dir(
    const std::filesystem::path& parent, std::string_view prefix)
{
  const auto n = spill_dir_counter().fetch_add(1, std::memory_order_relaxed);
  return parent / std::format("{}-{}-{}", prefix, ::getpid(), n);
}

void SpillStore::submit(std::string key, Writer writer)
{
  {
    const std::scoped_lock lock(m_mtx_);
    m_pending_.insert(key);
    m_known_.insert(key);
    m_failed_.erase(key);
    m_queue_.emplace_back(std::move(key), std::move(writer));
  }
  m_cv_.notify_all();
}

void SpillStore::worker_loop(const std::stop_token& stop)
{
  while (true) {
    std::pair<std::string, Writer> task;
    {
      std::unique_lock lock(m_mtx_);
      m_cv_.wait(lock,
                 [&] { return !m_queue_.empty() || stop.stop_requested(); });
      if (m_queue_.empty()) {
        return;  // stop requested and nothing left to flush
      }
      task = std::move(m_queue_.front());
      m_queue_.pop_front();
    }

    // The write itself runs OFF the lock.
    bool failed = false;
    try {
      task.second(m_dir_ / task.first);
    } catch (const std::exception& e) {
      failed = true;
      SPDLOG_WARN("spill: failed to write '{}': {}", task.first, e.what());
    }

    {
      const std::scoped_lock lock(m_mtx_);
      if (const auto it = m_pending_.find(task.first); it != m_pending_.end()) {
        m_pending_.erase(it);
      }
      if (failed) {
        m_failed_.insert(task.first);
      }
    }
    m_cv_.notify_all();
  }
}

bool SpillStore::wait(const std::string& key)
{
  std::unique_lock lock(m_mtx_);
  if (!m_known_.contains(key)) {
    return false;
  }
  m_cv_.wait(lock, [&] { return !m_pending_.contains(key); });
  return true;
}

void SpillStore::drain()
{
  std::unique_lock lock(m_mtx_);
  m_cv_.wait(lock, [&] { return m_pending_.empty(); });
}

bool SpillStore::known(const std::string& key) const
{
  const std::scoped_lock lock(m_mtx_);
  return m_known_.contains(key);
}

std::filesystem::path SpillStore::blob_path(const std::string& key) const
{
  auto p = m_dir_ / key;
  p += kBlobExtension;
  return p;
}

void SpillStore::put_blob(std::string key, CompressedBuffer buf)
{
  if (buf.xor_base != nullptr) {
    throw std::invalid_argument(
        std::format("spill: blob '{}' is an XOR delta", key));
  }
  {
    const std::scoped_lock lock(m_mtx_);
    m_blob_bytes_ += buf.data.size();
  }
  submit(std::move(key),
         [buf = std::move(buf)](const std::filesystem::path& stem)
         {
           auto path = stem;
           path += kBlobExtension;
           const auto bytes = spill_blob_encode(buf);
           if (auto w = fio::write_atomic(path, bytes, fio::FileClass::bulk);
               !w) {
             throw std::runtime_error(w.error().message());
           }
         });
}

CompressedBuffer SpillStore::get_blob(const std::string& key)
{
  if (!wait(key)) {
    throw std::runtime_error(
        std::format("spill: no blob '{}' in '{}'", key, m_dir_.string()));
  }
  {
    const std::scoped_lock lock(m_mtx_);
    if (m_failed_.contains(key)) {
      throw std::runtime_error(
          std::format("spill: the write of blob '{}' failed", key));
    }
  }
  return spill_blob_decode(blob_path(key));
}

void SpillStore::erase(const std::string& key)
{
  std::ignore = wait(key);
  {
    const std::scoped_lock lock(m_mtx_);
    m_known_.erase(key);
    m_failed_.erase(key);
  }
  std::error_code ec;
  std::filesystem::remove(blob_path(key), ec);
}

std::size_t SpillStore::blob_bytes_written() const noexcept
{
  const std::scoped_lock lock(m_mtx_);
  return m_blob_bytes_;
}

}  // namespace gtopt
