/**
 * @file      output_sink.hpp
 * @brief     The byte sink of the no-Arrow build (issue #1053)
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * With Arrow ON, gtopt's staging layer writes through
 * ``arrow::io::OutputStream`` (see staged_output.hpp, where
 * ``OutputStreamPtr`` is that type).  With Arrow OFF there is no Arrow:
 * ``OutputStreamPtr`` is ``std::shared_ptr<OutputSink>``, this minimal
 * byte sink.  Same contract as Arrow's stream — write, close, abort,
 * closed — with ``std::expected`` errors instead of ``arrow::Status``.
 *
 * The implementations live next to their Arrow counterparts:
 * staged_output.cpp (the file sink), output_hash_registry.cpp (the
 * hashing sink) and confidential_mode.cpp (the sealing sink) build one
 * backend or the other from ``#if GTOPT_USE_ARROW``.
 */

#pragma once

#include <expected>
#include <memory>
#include <string>
#include <string_view>

namespace gtopt
{

/// A byte sink: the no-Arrow stand-in for `arrow::io::OutputStream`.
class OutputSink
{
public:
  OutputSink(const OutputSink&) = delete;
  OutputSink(OutputSink&&) = delete;
  auto operator=(const OutputSink&) -> OutputSink& = delete;
  auto operator=(OutputSink&&) -> OutputSink& = delete;
  virtual ~OutputSink() = default;

  /// Append @p bytes; an error stops the stream (the caller abandons it).
  [[nodiscard]] virtual auto write(std::string_view bytes)
      -> std::expected<void, std::string> = 0;
  /// Flush and finish; idempotent.
  [[nodiscard]] virtual auto close() -> std::expected<void, std::string> = 0;
  /// Discard without finishing (no error reporting).
  virtual void abort() noexcept = 0;
  /// close() succeeded.
  [[nodiscard]] virtual auto closed() const noexcept -> bool = 0;

protected:
  OutputSink() = default;
};

/// The staged-output stream type (see staged_output.hpp for the alias).
using OutputStreamPtr = std::shared_ptr<OutputSink>;

}  // namespace gtopt
