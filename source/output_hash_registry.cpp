/**
 * @file      output_hash_registry.cpp
 * @brief     Streaming SHA-256 of the output files (gtopt_core)
 * @date      2026-12-07
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cstdint>
#include <exception>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <system_error>
#include <utility>

#if GTOPT_USE_ARROW
#  include <arrow/buffer.h>
#  include <arrow/io/interfaces.h>
#  include <arrow/result.h>
#  include <arrow/status.h>
#endif
#include <gtopt/logging.hpp>
#include <gtopt/output_hash_registry.hpp>
#include <gtopt/sha256.hpp>

namespace gtopt::output_cert
{

namespace
{

namespace fs = std::filesystem;

/// The registry key of @p path: absolute and lexically normal.
[[nodiscard]] std::string hash_registry_key(const fs::path& path)
{
  std::error_code ec;
  const auto abs = fs::absolute(path, ec);
  return (ec ? path : abs).lexically_normal().string();
}

#if GTOPT_USE_ARROW

/// Arrow output stream that hashes what it forwards.
class HashingOutputStream final : public arrow::io::OutputStream
{
public:
  HashingOutputStream(std::shared_ptr<arrow::io::OutputStream> inner,
                      std::string path)
      : m_inner_(std::move(inner))
      , m_path_(std::move(path))
  {
  }

  HashingOutputStream(const HashingOutputStream&) = delete;
  HashingOutputStream& operator=(const HashingOutputStream&) = delete;
  HashingOutputStream(HashingOutputStream&&) = delete;
  HashingOutputStream& operator=(HashingOutputStream&&) = delete;

  // A destructor must not throw: finish() allocates (digest text, the
  // registry's normalised path) and an exception here is std::terminate.
  ~HashingOutputStream() override
  {
    try {
      if (!m_close_failed_) {
        finish();
      }
    } catch (const std::exception& e) {
      SPDLOG_ERROR(
          "output cert: cannot record the digest of {}: {}", m_path_, e.what());
    }
  }

  arrow::Status Write(const void* data, int64_t nbytes) override
  {
    if (nbytes < 0) {
      return arrow::Status::Invalid("negative write size");
    }
    auto st = m_inner_->Write(data, nbytes);
    if (st.ok() && nbytes > 0) {
      // Hash what was actually written.  A zero-size write is forwarded
      // but not hashed: with nbytes == 0 `data` may be null, and a
      // pointer+size std::span over a null pointer is UB by contract.
      m_sha_.update(std::span {static_cast<const std::byte*>(data),
                               static_cast<std::size_t>(nbytes)});
      m_size_ += static_cast<std::uint64_t>(nbytes);
    }
    return st;
  }

  arrow::Status Write(const std::shared_ptr<arrow::Buffer>& data) override
  {
    return Write(data->data(), data->size());
  }

  arrow::Status Flush() override { return m_inner_->Flush(); }

  arrow::Status Close() override
  {
    auto st = m_inner_->Close();
    if (st.ok()) {
      finish();
    } else {
      // The file is incomplete: never record its digest (and keep the
      // destructor from recording it), so the certificate cannot certify
      // "streamed" with the hash of a truncated output.
      m_close_failed_ = true;
    }
    return st;
  }

  arrow::Result<int64_t> Tell() const override { return m_inner_->Tell(); }

  [[nodiscard]] bool closed() const override { return m_inner_->closed(); }

private:
  void finish()
  {
    if (m_done_) {
      return;
    }
    m_done_ = true;
    OutputHashRegistry::instance().record(
        m_path_, m_sha_.hex_digest(), m_size_);
  }

  std::shared_ptr<arrow::io::OutputStream> m_inner_;
  std::string m_path_;
  Sha256 m_sha_;
  std::uint64_t m_size_ {0};
  bool m_done_ {false};
  bool m_close_failed_ {false};
};

#else  // GTOPT_USE_ARROW — the native hashing sink (issue #1053)

/// Output sink that hashes what it forwards.
class HashingOutputStream final : public OutputSink
{
public:
  HashingOutputStream(OutputStreamPtr inner, std::string path)
      : m_inner_(std::move(inner))
      , m_path_(std::move(path))
  {
  }
  HashingOutputStream(const HashingOutputStream&) = delete;
  HashingOutputStream& operator=(const HashingOutputStream&) = delete;
  HashingOutputStream(HashingOutputStream&&) = delete;
  HashingOutputStream& operator=(HashingOutputStream&&) = delete;

  auto write(std::string_view bytes)
      -> std::expected<void, std::string> override
  {
    auto ok = m_inner_->write(bytes);
    if (ok) {
      if (!bytes.empty()) {
        m_sha_.update(std::as_bytes(std::span {bytes.data(), bytes.size()}));
        m_size_ += static_cast<std::uint64_t>(bytes.size());
      }
    }
    return ok;
  }

  auto close() -> std::expected<void, std::string> override
  {
    auto ok = m_inner_->close();
    if (ok) {
      finish();
    } else {
      // The file is incomplete: never record its digest.
      m_close_failed_ = true;
    }
    return ok;
  }

  void abort() noexcept override
  {
    m_inner_->abort();
    m_close_failed_ = true;
  }

  [[nodiscard]] auto closed() const noexcept -> bool override
  {
    return m_inner_->closed();
  }

  ~HashingOutputStream() override
  {
    try {
      if (!m_close_failed_) {
        finish();
      }
    } catch (const std::exception& e) {
      SPDLOG_ERROR(
          "output cert: cannot record the digest of {}: {}", m_path_, e.what());
    }
  }

private:
  void finish()
  {
    if (m_done_) {
      return;
    }
    m_done_ = true;
    OutputHashRegistry::instance().record(
        m_path_, m_sha_.hex_digest(), m_size_);
  }

  OutputStreamPtr m_inner_;
  std::string m_path_;
  Sha256 m_sha_;
  std::uint64_t m_size_ {0};
  bool m_done_ {false};
  bool m_close_failed_ {false};
};

#endif  // GTOPT_USE_ARROW

}  // namespace

OutputHashRegistry& OutputHashRegistry::instance()
{
  static OutputHashRegistry reg;
  return reg;
}

void OutputHashRegistry::reset(bool active)
{
  const std::scoped_lock lock(m_mutex_);
  m_active_ = active;
  m_entries_.clear();
}

bool OutputHashRegistry::active() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_active_;
}

void OutputHashRegistry::record(const fs::path& path,
                                std::string sha256,
                                std::uint64_t size)
{
  const std::scoped_lock lock(m_mutex_);
  if (!m_active_) {
    return;
  }
  m_entries_[hash_registry_key(path)] = Entry {
      .sha256 = std::move(sha256),
      .size = size,
  };
}

void OutputHashRegistry::rename(const fs::path& from, const fs::path& to)
{
  const std::scoped_lock lock(m_mutex_);
  const auto node = m_entries_.extract(hash_registry_key(from));
  if (node.empty()) {
    return;
  }
  m_entries_.insert_or_assign(hash_registry_key(to), std::move(node.mapped()));
}

void OutputHashRegistry::forget(const fs::path& path)
{
  const std::scoped_lock lock(m_mutex_);
  m_entries_.erase(hash_registry_key(path));
}

std::map<std::string, OutputHashRegistry::Entry> OutputHashRegistry::entries()
    const
{
  const std::scoped_lock lock(m_mutex_);
  return m_entries_;
}

OutputStreamPtr hashing_stream(OutputStreamPtr inner, const fs::path& path)
{
  if (!OutputHashRegistry::instance().active()) {
    return inner;
  }
  return std::make_shared<HashingOutputStream>(std::move(inner), path.string());
}

}  // namespace gtopt::output_cert
