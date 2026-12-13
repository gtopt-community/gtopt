/**
 * @file      output_hash_registry.hpp
 * @brief     Streaming SHA-256 of the output files (gtopt_core)
 * @date      2026-12-07
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Split out of output_cert.hpp so that the file writers (file_io,
 * staged_output) can live in gtopt_core; the certificate itself
 * (output_cert.cpp) stays in libgtopt and reads `entries()`.
 */

#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace arrow::io
{
class OutputStream;
}  // namespace arrow::io

namespace gtopt::output_cert
{

/// Streaming SHA-256 of the files the run writes.
class OutputHashRegistry
{
public:
  static OutputHashRegistry& instance();

  struct Entry
  {
    std::string sha256 {};
    std::uint64_t size {0};
  };

  void reset(bool active);
  [[nodiscard]] bool active() const;
  void record(const std::filesystem::path& path,
              std::string sha256,
              std::uint64_t size);
  /// Move the entry of @p from (a staged `.tmp` file) to @p to, the name
  /// it was renamed to.  No-op when @p from has no entry.
  void rename(const std::filesystem::path& from,
              const std::filesystem::path& to);
  /// Drop the entry of @p path (a staged file that was deleted).
  void forget(const std::filesystem::path& path);
  /// `absolute normal path -> entry`.
  [[nodiscard]] std::map<std::string, Entry> entries() const;

private:
  mutable std::mutex m_mutex_;
  bool m_active_ {false};
  std::map<std::string, Entry> m_entries_;
};

/// Wrap @p inner so every byte written is hashed; the digest is recorded
/// in the registry when the stream is closed (or destroyed).  Returns
/// @p inner unchanged when the registry is inactive.
[[nodiscard]] std::shared_ptr<arrow::io::OutputStream> hashing_stream(
    std::shared_ptr<arrow::io::OutputStream> inner,
    const std::filesystem::path& path);

}  // namespace gtopt::output_cert
