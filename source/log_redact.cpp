/**
 * @file      log_redact.cpp
 * @brief     Optional redaction of absolute paths in log output
 * @date      2026-11-28
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <atomic>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <gtopt/log_redact.hpp>
#include <spdlog/formatter.h>
#include <spdlog/pattern_formatter.h>

namespace gtopt
{

namespace
{

// Process-wide switch set from the CLI; atomic for the logger threads.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<bool> g_redact_paths {false};

[[nodiscard]] constexpr bool starts_path_after(char c) noexcept
{
  constexpr std::string_view lead = " \t'\"([<=,:";
  return lead.contains(c);
}

[[nodiscard]] constexpr bool ends_path(char c) noexcept
{
  constexpr std::string_view stop = " \t\n\r'\")]>,";
  return stop.contains(c);
}

/// Formatter decorator: format with the wrapped formatter, then redact.
class RedactingFormatter final : public spdlog::formatter
{
public:
  explicit RedactingFormatter(std::unique_ptr<spdlog::formatter> inner)
      : m_inner_(std::move(inner))
  {
  }

  void format(const spdlog::details::log_msg& msg,
              spdlog::memory_buf_t& dest) override
  {
    spdlog::memory_buf_t raw;
    m_inner_->format(msg, raw);
    const auto out = redact_paths(std::string_view {raw.data(), raw.size()});
    dest.append(out.data(), out.data() + out.size());
  }

  [[nodiscard]] std::unique_ptr<spdlog::formatter> clone() const override
  {
    return std::make_unique<RedactingFormatter>(m_inner_->clone());
  }

private:
  std::unique_ptr<spdlog::formatter> m_inner_;
};

}  // namespace

std::string redact_paths(std::string_view text)
{
  std::string out;
  out.reserve(text.size());
  std::size_t i = 0;
  while (i < text.size()) {
    const bool path_start =
        text[i] == '/' && (i == 0 || starts_path_after(text[i - 1]));
    if (!path_start) {
      out.push_back(text[i]);
      ++i;
      continue;
    }
    std::size_t end = i;
    while (end < text.size() && !ends_path(text[end])) {
      ++end;
    }
    const auto token = text.substr(i, end - i);
    const auto last = token.rfind('/');
    if (last == 0 || last == std::string_view::npos) {
      out.append(token);  // `/` or `/name`: not a directory path
    } else {
      out.append(".../");
      out.append(token.substr(last + 1));
    }
    i = end;
  }
  return out;
}

void set_log_path_redaction(bool on) noexcept
{
  g_redact_paths.store(on, std::memory_order_relaxed);
}

bool log_path_redaction() noexcept
{
  return g_redact_paths.load(std::memory_order_relaxed);
}

std::unique_ptr<spdlog::formatter> make_log_formatter(
    const std::string& pattern)
{
  auto plain = std::make_unique<spdlog::pattern_formatter>(pattern);
  if (!log_path_redaction()) {
    return plain;
  }
  return std::make_unique<RedactingFormatter>(std::move(plain));
}

}  // namespace gtopt
