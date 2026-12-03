// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_log_redact.cpp
 * @brief     --redact-paths: absolute paths in log lines
 * @date      2026-11-28
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <memory>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/log_redact.hpp>
#include <spdlog/details/log_msg.h>
#include <spdlog/formatter.h>

using namespace gtopt;

namespace
{

/// Restore the process-wide switch on scope exit.
struct RedactionGuard
{
  bool saved {log_path_redaction()};
  RedactionGuard() = default;
  RedactionGuard(const RedactionGuard&) = delete;
  RedactionGuard& operator=(const RedactionGuard&) = delete;
  RedactionGuard(RedactionGuard&&) = delete;
  RedactionGuard& operator=(RedactionGuard&&) = delete;
  ~RedactionGuard() { set_log_path_redaction(saved); }
};

[[nodiscard]] std::string format_with(spdlog::formatter& f,
                                      std::string_view text)
{
  const spdlog::details::log_msg msg {
      "",
      spdlog::level::info,
      spdlog::string_view_t {text.data(), text.size()}};
  spdlog::memory_buf_t buf;
  f.format(msg, buf);
  return {buf.data(), buf.size()};
}

}  // namespace

TEST_CASE("redact_paths rewrites absolute paths only")  // NOLINT
{
  CHECK(redact_paths("reading /home/u/cases/x/demand.parquet now")
        == "reading .../demand.parquet now");
  CHECK(redact_paths("/abs/start.json") == ".../start.json");
  CHECK(redact_paths("file '/tmp/a/b.lp' written")
        == "file '.../b.lp' written");
  CHECK(redact_paths("dir=/var/lib/gtopt/out, ok") == "dir=.../out, ok");
  CHECK(redact_paths("(see /a/b/c)") == "(see .../c)");
  CHECK(redact_paths("path:/x/y") == "path:.../y");
  CHECK(redact_paths("/a/b/ and /c/d")
        == ".../ and .../d");  // trailing slash: empty last component

  SUBCASE("non-paths survive")
  {
    CHECK(redact_paths("rate 10 MW/h, 1/2 of /s") == "rate 10 MW/h, 1/2 of /s");
    CHECK(redact_paths("relative/dir/file.json") == "relative/dir/file.json");
    CHECK(redact_paths("") == "");
    CHECK(redact_paths("/") == "/");
    CHECK(redact_paths("no slashes here") == "no slashes here");
  }
}

TEST_CASE("make_log_formatter honours the redaction switch")  // NOLINT
{
  const RedactionGuard guard;
  constexpr std::string_view line = "output /home/u/out/sol.parquet";

  set_log_path_redaction(/*on=*/false);
  CHECK_FALSE(log_path_redaction());
  auto plain = make_log_formatter("%v");
  CHECK(format_with(*plain, line).starts_with(line));

  set_log_path_redaction(/*on=*/true);
  CHECK(log_path_redaction());
  auto redacted = make_log_formatter("%v");
  const auto out = format_with(*redacted, line);
  CHECK(out.starts_with("output .../sol.parquet"));
  CHECK_FALSE(out.contains("/home/u"));

  // clone() keeps the redaction (spdlog clones formatters per sink).
  auto cloned = redacted->clone();
  CHECK(format_with(*cloned, line).starts_with("output .../sol.parquet"));

  // The plain formatter made while off stays plain.
  CHECK(format_with(*plain, line).contains("/home/u/out"));
}
