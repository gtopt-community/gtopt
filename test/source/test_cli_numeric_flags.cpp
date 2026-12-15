// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cli_numeric_flags.cpp
 * @brief     Numeric CLI flags parse the whole value (no std::stoi prefix)
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The typed CLI options used `std::stoi` / `std::stod`, which stop at
 * the first character they cannot use: `--threads 4x` ran with 4
 * threads and `--mip-gap 0.01%` with 0.01.  `--aperture-chunk-size 7x`
 * was dropped without a word, and `--memory-limit 5X` /
 * `--algorithm 9` failed after the command line was accepted, without
 * the option name..
 */

#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cli_options.hpp>
#include <gtopt/gtopt_cli.hpp>
#include <gtopt/main_options.hpp>
#include <spdlog/spdlog.h>

using namespace gtopt;

namespace
{

struct CnfRun
{
  int code {-1};
  std::string out;
};

/// gtopt_cli_main() on @p args (restores the spdlog level it changes).
CnfRun cnf_run(const std::vector<std::string>& args)
{
  const auto level = spdlog::get_level();
  std::ostringstream out;
  std::ostringstream err;
  const int code = gtopt_cli_main(args, out, err, /*stdout_is_tty=*/true);
  spdlog::set_level(level);
  return CnfRun {
      .code = code,
      .out = out.str(),
  };
}

}  // namespace

TEST_CASE("cli::parse_number_value parses the whole value")  // NOLINT
{
  CHECK(cli::parse_number_value<int>("4") == 4);
  CHECK(cli::parse_number_value<int>("+4") == 4);
  CHECK(cli::parse_number_value<int>("-7") == -7);
  CHECK(cli::parse_number_value<int>("2147483647")
        == std::numeric_limits<int>::max());
  CHECK(cli::parse_number_value<double>("1e-3") == doctest::Approx(1e-3));
  CHECK(cli::parse_number_value<double>("+0.5") == doctest::Approx(0.5));

  for (const std::string_view bad :
       {"4x", "1.5", "4e3", "", "+", "-", "+-1", " 4", "4 ", "0x10"})
  {
    CAPTURE(bad);
    CHECK_THROWS_AS(std::ignore = cli::parse_number_value<int>(bad),
                    std::invalid_argument);
  }
  for (const std::string_view bad : {"0.01%", "1e", "1.5.2", "60s", ""}) {
    CAPTURE(bad);
    CHECK_THROWS_AS(std::ignore = cli::parse_number_value<double>(bad),
                    std::invalid_argument);
  }
  CHECK_THROWS_AS(std::ignore = cli::parse_number_value<int>("2147483648"),
                  std::out_of_range);
  CHECK_THROWS_AS(std::ignore = cli::parse_number_value<double>("1e400"),
                  std::out_of_range);
}

TEST_CASE("numeric CLI flags: usage error naming flag and value")  // NOLINT
{
  struct Case
  {
    std::vector<std::string> args;
    std::string message;
  };
  for (const auto& [args, message] :
       std::vector<Case> {
           {.args = {"--threads", "4x"},
            .message = "invalid value '4x' for option '--threads'"},
           {.args = {"--threads", "1.5"},
            .message = "invalid value '1.5' for option '--threads'"},
           {.args = {"--mip-gap", "0.01%"},
            .message = "invalid value '0.01%' for option '--mip-gap'"},
           {.args = {"--time-limit", "60s"},
            .message = "invalid value '60s' for option '--time-limit'"},
           {.args = {"--threads", "99999999999"},
            .message =
                "value '99999999999' out of range for option '--threads'"},
           {.args = {"--lp-only", "maybe"},
            .message = "invalid value 'maybe' for option '--lp-only'"},
           {.args = {"--aperture-chunk-size", "7x"},
            .message = "invalid value '7x' for option '--aperture-chunk-size'"},
           {.args = {"--memory-limit", "5X"},
            .message = "invalid value '5X' for option '--memory-limit'"},
           {.args = {"--swap-limit", "0x10M"},
            .message = "invalid value '0x10M' for option '--swap-limit'"},
           {.args = {"--algorithm", "9"},
            .message = "invalid value '9' for option '--algorithm'"},
       })
  {
    CAPTURE(message);
    const auto r = cnf_run(args);
    CHECK(r.code == 2);
    CHECK(r.out.starts_with("ERROR: " + message));
  }
}

TEST_CASE("string-typed numeric flags: valid values pass the check")  // NOLINT
{
  const auto desc = make_options_description();
  cli::variables_map vm;
  const std::vector<std::string> args {
      "--aperture-chunk-size",
      "auto",
      "--memory-limit",
      "5G",
      "--swap-limit",
      "300 M",
      "--swap-growth",
      "64",
      "--algorithm",
      "barrier",
  };
  cli::store(cli::command_line_parser(args).options(desc), vm);
  CHECK_NOTHROW(check_cli_string_numbers(vm));
}

TEST_CASE("parse_memory_size names the option")  // NOLINT
{
  CHECK(parse_memory_size("300 M ") == doctest::Approx(300.0));
  CHECK(parse_memory_size(" 2GB") == doctest::Approx(2048.0));
  CHECK(parse_memory_size("+1.5G") == doctest::Approx(1536.0));
  try {
    std::ignore = parse_memory_size("5X", "memory-limit");
    FAIL("no exception");
  } catch (const cli::parse_error& e) {
    CHECK(std::string {e.what()}.starts_with(
        "invalid value '5X' for option '--memory-limit'"));
  }
  CHECK_THROWS_AS(std::ignore = parse_memory_size("0x10M"), cli::parse_error);
  CHECK_THROWS_AS(std::ignore = parse_memory_size("1e"), cli::parse_error);
}

TEST_CASE("parse_aperture_chunk_size: whole integer or auto")  // NOLINT
{
  CHECK(parse_aperture_chunk_size("+4") == 4);
  CHECK_FALSE(parse_aperture_chunk_size(" 4").has_value());
  CHECK_FALSE(parse_aperture_chunk_size("4 ").has_value());
  CHECK_FALSE(parse_aperture_chunk_size("1.5").has_value());
  CHECK_FALSE(parse_aperture_chunk_size("99999999999").has_value());
}
